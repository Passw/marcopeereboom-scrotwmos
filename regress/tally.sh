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

# The tally every shell suite shares.  Source it after the usage
# check, set PLAN, assert with pass/fail, announce lost coverage with
# skip_note, and end with tally_done.
#
# PLAN is the number of asserts a full run makes, and it is the
# denominator.  It never moves.  A run that reaches fewer asserts has
# skipped work it never announced — an early return after a failure,
# an else branch with no assert in it — and that is a failure, not a
# smaller suite.  A skip states how many asserts it stands for, so
# announced skips reconcile against the plan too.  A run that reaches
# more asserts than planned is a stale plan, and fails the same way.

# A suite run from inside a desktop must not inherit it.  spectrwm
# exports SWM_STARTED (swm-x11 then reads its start as a re-exec and
# skips every autorun) and LD_PRELOAD (its libswmhack); either silently
# changes what the WM under test does.  Drop them for every suite.
unset SWM_STARTED SWM_RESTART LD_PRELOAD

PASS=0
FAIL=0
SKIPPED=0

pass() {
	PASS=$((PASS + 1))
	printf "  PASS: %s\n" "$1"
}

# tally_fail <what> [<detail>].  A suite that wants context on every
# failure redefines fail() around this; it does not redefine the
# count.
tally_fail() {
	FAIL=$((FAIL + 1))
	printf "  FAIL: %s\n" "$1"
	[ $# -gt 1 ] && printf "    %s\n" "$2"
	return 0
}

fail() {
	tally_fail "$@"
}

# skip_note <why> <asserts it stands for>.  The count is not optional:
# a skip that cannot say what it skipped is not announced coverage.
skip_note() {
	SKIPPED=$((SKIPPED + ${2:?skip_note: how many asserts does this skip stand for}))
	printf "  SKIP: %s (%d asserts)\n" "$1" "$2"
}

# Nothing ran, so there is nothing to reconcile: say so and leave.
# With FAIL_ON_SKIP=1 a suite that did not run is the failure.
skip() {
	echo "SKIP: $1"
	if [ "${FAIL_ON_SKIP:-0}" = 1 ]; then
		echo "FAIL_ON_SKIP: this suite did not run at all"
		exit 1
	fi
	exit 0
}

# A live session owns /sys/fs/cgroup/scrotwm and its named session
# cgroups (work, vm, ...).  A test that boots its own compositor places
# sessions in the SAME tree and its cleanup removes cgroups there -- so
# run one on a box where a live compositor is up and the test's cleanup
# tears down the live session's cgroups with it.  Refuse: if any session
# cgroup under the root holds a process, a live session is up and this
# test must not touch the tree.  Every suite that boots a compositor or
# writes the cgroup hierarchy calls this right after its root check,
# before it starts anything.  It skips (does not fail): these run on a
# box with no live desktop.
cgroup_guard() {
	_root=/sys/fs/cgroup/scrotwm
	[ -d "$_root" ] || return 0
	for _cg in "$_root"/*/; do
		[ -d "$_cg" ] || continue
		# cgroup.procs is root-owned 0700; a session cgroup that still
		# holds a process is a live session.  These suites hold
		# passwordless sudo (checked just above this call), so read it
		# as root -- an unprivileged cat returns empty and would miss a
		# live session, which is the failure this guard exists to stop.
		if [ -n "$(sudo -n cat "$_cg/cgroup.procs" 2>/dev/null)" ]; then
			skip "a live session owns $_root ($_cg); refusing to run a cgroup/VM test beside it"
		fi
	done
	return 0
}

# own_mounts "$@": a suite that mounts over the box's paths (/etc,
# /usr/lib) runs in a mount namespace of its own, every mount private;
# outside one (runbox's) it runs itself again in a new one.  It calls
# this right after its root check, before it mounts anything.
own_mounts() {
	[ "$(readlink /proc/self/ns/mnt)" != "$(readlink /proc/1/ns/mnt)" ] ||
	    exec unshare -m --propagation private sh "$0" "$@"
}

# cgroup_sweep: the session cgroups the suite's compositor made under
# /sys/fs/cgroup/scrotwm, then the root when it is empty -- the
# children first, since rmdir is not recursive and a leftover child
# leaves the root for the next run to trip over.  cgroup_guard has
# proven no live session owns the tree.
cgroup_sweep() {
	for _cg in /sys/fs/cgroup/scrotwm/*; do
		[ -d "$_cg" ] || continue
		sudo -n rmdir "$_cg" 2>/dev/null || true
	done
	sudo -n rmdir /sys/fs/cgroup/scrotwm 2>/dev/null || true
}

# Run the command every tenth of a second until it succeeds, for at
# most tenths of them: 0 when it did, 1 when time ran out.  A wait on
# the thing itself, never a sleep standing in for it.
poll() {
	_pt="$1"; shift; _pn=0
	while [ "$_pn" -lt "$_pt" ]; do
		"$@" && return 0
		sleep 0.1
		_pn=$((_pn + 1))
	done
	return 1
}

# wait_log <pattern> <file> <tenths>: until the file has a line matching
# the (basic regular expression) pattern.  -a: a serial log is not text.
wait_log() {
	poll "$3" grep -qas -- "$1" "$2"
}

# The lines of file that match the extended regex pattern; 0 for none,
# or for no file yet.
lines_matching() {
	_lm=$(grep -cE "$2" "$1" 2> /dev/null || true)
	[ -n "$_lm" ] || _lm=0
	echo "$_lm"
}

# wait_lines_above <file> <pattern> <before> <tenths>: until file has
# more lines matching pattern than before.  wait_log asks whether a
# thing has ever been said, and a log is cumulative: the second case to
# wait for "workspace 2 shown" is answered by the first case's line.
# So take the count first and wait for it to grow.
lines_above() {
	[ "$(lines_matching "$1" "$2")" -gt "$3" ]
}
wait_lines_above() {
	poll "$4" lines_above "$1" "$2" "$3"
}

# Whether pid is gone, or a zombie no one has reaped.  "kill -0"
# succeeds on a zombie under ksh and loksh and fails under dash, which
# reaps first, so a poll on it cannot tell "went on TERM" from "never
# will"; the kernel's state field answers the same in every shell, and
# any user may read it, root's processes included.  comm can hold
# spaces and parentheses, so the state is read after the last ')'.
exited() {
	_s=$(sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f1)
	case "$_s" in
	"" | Z)	return 0 ;;
	esac
	return 1
}

# kill_bounded <pid> <tenths> [command...]: TERM, up to tenths of a
# second for it to go, then KILL, then reap; the kills run through
# command (sudo -n for root's process).  Nothing for an empty pid.  A
# loop this delicate written out in every suite is that many chances
# to write it differently.
kill_bounded() {
	[ -n "$1" ] || return 0
	_kp="$1"; _kt="$2"; shift 2
	"$@" kill "$_kp" 2>/dev/null || true
	poll "$_kt" exited "$_kp"
	"$@" kill -9 "$_kp" 2>/dev/null || true
	wait "$_kp" 2>/dev/null || true
}

# has <log> <fixed string> <what>: the assert that the log says it,
# its tail shown when it does not.  hasnt: that it does not, the lines
# that do shown when it does.
has() {
	if grep -qF -- "$2" "$1"; then
		pass "$3"
	else
		fail "$3" "no \"$2\" in $(basename "$1")"
		tail -15 "$1" | sed 's/^/    /'
	fi
}
hasnt() {
	if grep -qF -- "$2" "$1"; then
		fail "$3" "$(grep -F -- "$2" "$1" | head -3)"
	else
		pass "$3"
	fi
}

# list_col <file> <name> <head>: a list's (swmtool vm or ct list) row
# name's word in the column its header, the first line, names head.
list_col() {
	awk -v n="$2" -v c="$3" 'NR == 1 { for (i = 1; i <= NF; i++) h[$i] = i }
	    $1 == n { print $h[c] }' "$1"
}

# list_key <file> <name> <key>: swmtool vm list -v's block of name, its
# key's values, a line each; with key state, the block's first line's.
list_key() {
	awk -v n="$2:" -v k="  $3: " '/^[^ ]/ { b = $1 == n }
	    b && k == "  state: " && $1 == n { print substr($0, length(n) + 2) }
	    b && index($0, k) == 1 { print substr($0, length(k) + 1) }' "$1"
}

# wl_socket <log> <runtime dir> <tenths> [pid]: the Wayland socket a
# compositor's log names, once it is there to connect to -- its name,
# or nothing after tenths of a second, or once pid is gone.
wl_socket() {
	_wl="$1"; _wd="$2"; _wt="$3"; _wp="${4:-}"; _wn=0
	while [ "$_wn" -lt "$_wt" ]; do
		_ws=$(sed -n 's/.*Running on Wayland display //p' "$_wl" \
		    2>/dev/null | head -1)
		if [ -n "$_ws" ] && [ -S "$_wd/$_ws" ]; then
			echo "$_ws"
			return 0
		fi
		[ -n "$_wp" ] && exited "$_wp" && break
		sleep 0.1
		_wn=$((_wn + 1))
	done
	return 1
}

# xvfb_start <WxHxD> <dir>: an Xvfb on a display nobody serves, so a
# test can never land on the one the person running it is looking at.
# XVFB_PID, and DPY its display; 1 with none in five seconds.
xvfb_start() {
	Xvfb -displayfd 3 -screen 0 "$1" 3> "$2/displaynum" \
	    > "$2/xvfb.log" 2>&1 &
	XVFB_PID=$!
	poll 50 test -s "$2/displaynum" || return 1
	DPY=":$(head -1 "$2/displaynum")"
}

# The lines the guest's static Mesa says when its host stops answering
# (bin/swm-wl/mesa.patch): libvdrm's bound, the Venus driver's watchdog.
LOST_NCTX="vdrm: the host did not answer in 5000 ms: the GPU device is lost"
LOST_VENUS="the GPU device is lost: the host's ring is not alive"

# The guest's programs and its kernel share the console, and a printk
# can land inside a program's line, even piece by piece: a line of the
# guest's (after the VMM's frame) that does not begin with a printk but
# holds one is a piece, kept up to the printk, and the pieces join the
# next line that holds none.  unsplit <log> writes <log>.j so joined.
unsplit() {
	awk '
	{
		if (match($0, /^vmm [0-9]+\| /) == 0) {
			print
			next
		}
		pre = substr($0, 1, RLENGTH)
		body = substr($0, RLENGTH + 1)
		if (body !~ /^\[ *[0-9]+\.[0-9]+\] / &&
		    match(body, /\[ *[0-9]+\.[0-9]+\] /)) {
			if (held == "")
				hpre = pre
			held = held substr(body, 1, RSTART - 1)
			next
		}
		# A kernel line with nothing before it: the held text goes on.
		if (held != "" && body ~ /^\[ *[0-9]+\.[0-9]+\] /) {
			print
			next
		}
		if (held != "") {
			$0 = hpre held body
			held = ""
		}
		print
	}' "$1" > "$1.j"
}

# render_node <driver>: the first DRM render node on that driver, as
# /dev/dri/renderD<n>; nothing without one.
render_node() {
	for _rn in /sys/class/drm/renderD*; do
		[ "$(basename "$(readlink -f "$_rn/device/driver" \
		    2>/dev/null)" 2>/dev/null)" = "$1" ] || continue
		echo "/dev/dri/$(basename "$_rn")"
		return
	done
}

# ctl_approver <runtime dir> <wayland socket> <scrotwmctl> <mod> <key>,
# for "&": each scrotwmctl client that waits approved as the keyboard
# does (wl_ctl.c) -- the clients' list opened (<mod>+Shift+<key>, its
# ctl_clients binding: u unless the config binds another), its first
# row, the oldest not approved, selected (Up) and approved (Return), the
# list closed (Escape); wtype's words in <runtime dir>/approver.err.
# ctl_approver_stop <pid> <runtime dir> <wayland socket>: it stopped,
# and a list it left open closed.  The compositor is the test build's
# (testkeys/swm-wl), whose program keyboards are a device's; a product
# build's take no approval from wtype.
ctl_approver() {
	while :; do
		if [ -n "$(XDG_RUNTIME_DIR="$1" "$3" waiting 2>/dev/null)" ]
		then
			env -u DISPLAY XDG_RUNTIME_DIR="$1" \
			    WAYLAND_DISPLAY="$2" wtype -M "$4" -M shift -k "$5" \
			    -m shift -m "$4" -k Up -k Return -k Escape \
			    2>>"$1/approver.err"
		fi
		sleep 0.5
	done
}
ctl_approver_stop() {
	kill "$1" 2>/dev/null
	wait "$1" 2>/dev/null
	env -u DISPLAY XDG_RUNTIME_DIR="$2" WAYLAND_DISPLAY="$3" \
	    wtype -k Escape 2>>"$2/approver.err"
}

# chord_args <keysym> [modifier...]: wtype's words for a chord, _k the
# key, _press and _release the modifiers -- wtype takes its arguments
# in order, so the modifiers go down before the key and up after it.
chord_args() {
	_k="$1"; shift
	_press=""
	_release=""
	for _m in "$@"; do
		_press="$_press -M $_m"
		_release="-m $_m $_release"
	done
}

# leg_spawn <runtime dir> <display> <command...>, for "&" only: it
# execs, so $! is the command itself and a stop stops what it means
# to, not a subshell that would leave the command running.
leg_spawn() {
	_ls_dir="$1"; _ls_sock="$2"; shift 2
	exec env -u DISPLAY WAYLAND_DISPLAY="$_ls_sock" \
	    XDG_RUNTIME_DIR="$_ls_dir" "$@" 2>> "$_ls_dir/wm.log"
}

# shot <name> [<x0> <y0> <x1> <y1> [minpct]]: the suite's capture_png
# <name>, for a person to look at; with a region, its capture_ppm into
# $WORKDIR/shot.ppm until $PPM_REGION says the region renders (a
# client needs time to map and draw), then the assert.  minpct
# defaults to 50 (solid windows); terminal text on black needs ~1.
shot() {
	_name="$1"
	shift
	if [ $# -lt 4 ]; then
		capture_png "$_name"
		echo "  shot: $_name.png"
		return 0
	fi
	_ok=0
	_tries=0
	while [ "$_tries" -lt 15 ]; do
		capture_ppm
		if "$PPM_REGION" "$WORKDIR/shot.ppm" "$@" \
		    > "$WORKDIR/shot.txt" 2>&1; then
			_ok=1
			break
		fi
		_tries=$((_tries + 1))
		sleep 1
	done
	capture_png "$_name"
	if [ "$_ok" -eq 1 ]; then
		pass "$_name renders"
	else
		cat "$WORKDIR/shot.txt" 2>/dev/null || true
		fail "$_name region ($1,$2)-($3,$4) not as expected"
	fi
}

# guest_probe <key> <end marker> <tenths>: a guest's probe, run the way
# the VM suites bind theirs -- workspace 2 shown, MOD+Shift+<key> sent
# through $WTYPE to the compositor on $_sock in $WORKDIR -- and its end
# marker awaited on $SERIAL.  guest_said <marker>: the guest printed it.
# The compositor logs a child's output prefixed with the command string,
# so a marker is "] <marker>", never the bare one: it is in the prefix.
guest_probe() {
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -k 2 -m logo 2>>"$LOG" || true
	sleep 1
	env XDG_RUNTIME_DIR="$WORKDIR" WAYLAND_DISPLAY="$_sock" \
	    "$WTYPE" -M logo -M shift -k "$1" -m shift -m logo 2>>"$LOG" || true
	wait_log "] $2" "$SERIAL" "$3"
}
guest_said() { grep -qa "] $1" "$SERIAL"; }

# guest_blob: BLOBFILE, the guest-std kernel blob $ROOT/build/kernel's
# index names; the suite skipped without one.
guest_blob() {
	[ -f "$ROOT/build/kernel/index" ] ||
	    skip "no kernel artifacts (make kernel)"
	_gb=$(awk '$1 == "guest-std" { print $4; exit }' \
	    "$ROOT/build/kernel/index")
	BLOBFILE="$ROOT/build/kernel/$_gb"
	[ -n "$_gb" ] && [ -f "$BLOBFILE" ] ||
	    skip "no guest-std blob in the index (make kernel)"
}

# guest_disk <name> <uid>: DISK, a guest's disk made once from $ROOTFS
# by make volume in VOLDIR, a fresh build/regress/<name>.XXXXXX.
# A flipped VM runs as its session_uid and the monitor opens the disk as
# that uid, so the disk is uid's and VOLDIR (mktemp makes it 0700) and
# every directory above it up to / must let others through: a 0700
# home is a skip, not a confusing boot failure.  (Not sudo -u: a box's
# sudoers may forbid an arbitrary uid.)  $WORKDIR keeps make's log.
# A scratch directory of this run's, $1.<pid>.XXXXXX, the pid the
# script's: sweep_dead takes one only once its run is gone.
run_dir() {
	mktemp -d "$1.$$.XXXXXX"
}

# make_volume <rootfs> <volume> <size> [VAR=value ...]: make volume
# (mk/volume.mk), its own graph and none of the calling make's flags.
make_volume() {
	_mv_r=$1 _mv_v=$2 _mv_s=$3
	shift 3
	MAKEFLAGS= MAKELEVEL= make -s -f "$ROOT/mk/volume.mk" volume \
	    ROOTFS="$_mv_r" VOLUME="$_mv_v" VOLUME_SIZE="$_mv_s" "$@"
}

# What a run killed outright (no trap fires on -9) left at $1.<pid>.*,
# each its mount gone first, by sudo as a root run's may be root's; a
# live run's never, another checkout's or this one's.  One named without
# a pid, as before run_dir, only a day old.
sweep_dead() {
	for _sd in "$1".*; do
		[ -e "$_sd" ] || continue
		_sp=${_sd#"$1".}
		_sp=${_sp%%.*}
		case $_sp in
		'' | *[!0-9]*)
			[ -n "$(find "$_sd" -maxdepth 0 -mmin +1440)" ] ||
			    continue ;;
		*)
			[ ! -d "/proc/$_sp" ] || continue ;;
		esac
		sudo -n umount "$_sd" 2>/dev/null ||
		    sudo -n umount -l "$_sd" 2>/dev/null
		sudo -n rm -rf -- "$_sd" 2>/dev/null
	done
}

guest_disk() {
	mkdir -p "$ROOT/build/regress"
	VOLDIR=$(run_dir "$ROOT/build/regress/$1")
	DISK="$VOLDIR/disk.img"
	make_volume "$ROOTFS" "$DISK" 4G > "$WORKDIR/volume.log" 2>&1 || {
		sed 's/^/    /' "$WORKDIR/volume.log"
		skip "make volume failed"
	}
	sudo -n chown "$2:$2" "$DISK" || skip "cannot own the disk"
	chmod 0755 "$VOLDIR"
	_gp="$DISK"
	while :; do
		_gp=$(dirname "$_gp")
		_gm=$(stat -c %a "$_gp" 2>/dev/null) || break
		case "$_gm" in
		*[1357])	;;
		*)		skip "an ancestor of the disk ($_gp, mode $_gm) lacks o+x for the session uid" ;;
		esac
		[ "$_gp" = / ] && break
	done
}

# disp_pick: the config line of a search program that keeps the
# disposables' list (MOD+Shift+p's, bind[disposable]) in
# $WORKDIR/displist and picks its first line at once: that key's press
# starts the first shape the workspace's session lists.
disp_pick() {
	printf 'program[search]\t\t= sh -c '\''tee %s/displist | head -n 1'\''\n' \
	    "$WORKDIR"
}

# vm_launch: swm-wl as root, the privsep monitor, headless on pixman,
# on $WORKDIR/swm.conf: its stdout, the guest's serial, to $SERIAL, its
# log to $LOG, its pid WM_ROOT.
vm_launch() {
	sudo -n env WLR_BACKENDS=headless WLR_RENDERER=pixman \
	    XDG_RUNTIME_DIR="$WORKDIR" HOME="$HOME" \
	    "$SWM_WL" -f "$WORKDIR/swm.conf" > "$SERIAL" 2> "$LOG" &
	WM_ROOT=$!
}

# wl_root_start: swm-wl as root on $WORK/swm.conf, headless on pixman,
# its output to $LOG; once it runs a display, WM_PID the compositor's
# own pid, not sudo's.
wl_root_start() {
	sudo env WLR_BACKENDS=headless WLR_RENDERER=pixman \
	    XDG_RUNTIME_DIR="$WORK" "$SWM_WL" -f "$WORK/swm.conf" \
	    > "$LOG" 2>&1 &
	wait_log 'Running on Wayland display' "$LOG" 300
	WM_PID=$(pgrep -f "swm-wl -f $WORK/swm.conf" | head -1)
}

tally_done() {
	_ran=$((PASS + FAIL + SKIPPED))
	echo ""
	echo "--- $PASS/$PLAN passed, $FAIL failed, $SKIPPED skipped ---"
	if [ "$_ran" -ne "$PLAN" ]; then
		echo "FAIL: the plan is $PLAN asserts and $_ran were reached"
		exit 1
	fi
	[ "$FAIL" -gt 0 ] && exit 1
	if [ "${FAIL_ON_SKIP:-0}" = 1 ] && [ "$SKIPPED" -gt 0 ]; then
		echo "FAIL_ON_SKIP: $SKIPPED asserts did not run; that is the failure"
		exit 1
	fi
	exit 0
}
