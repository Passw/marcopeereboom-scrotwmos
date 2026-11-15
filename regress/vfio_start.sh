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
# vfio_start.sh -- VFIO's M4 and M6 on a Meteor Lake laptop's Ada
# (doc/design-vm-vfio.md, "The measure"), as root, on Void's kernel.
# M4, read before the card is taken: its root port's slot, AER, DPC and
# Root Control; the boot's _OSC lines; vfio's allow_unsafe_interrupts; an
# "IRQ injection" line or none; the IOMMU unit that serves the card and
# its Snoop Control bit.  M6: the card on vfio-pci with its power on,
# then vfio_start's ten starts of swm-vmm with it: 3 GiB, 8 vCPUs, Void's
# kernel KVER with an initramfs of pci_client alone, which says the
# guest's bus and powers off.  The card goes back to nvidia on every
# exit (regress/ada_hold.sh).
#
# usage: sudo sh regress/vfio_start.sh <pci address> <outdir>
#   env: BUILDDIR (default <repo>/build), KVER (default 7.2.9_1), KERNEL
#   (the guest's kernel, default /boot/vmlinuz-KVER), INITRD (its -i,
#   default an initramfs of INIT alone, a static program of regress/,
#   default pci_client; win_copy times the window's copy), DISK (the
#   guest's -b, a volume, default none), RUNS (default 10), GUEST_S
#   (the guest's own end, -t, default the harness's), WIRE (a size, WxH:
#   the guest held through vm_wire_test -s -H instead of the starts,
#   its frames read for WIRE_S seconds, default 30, and WIRE_SPAWN,
#   a command, spawned in the guest 5 s after the size, so something
#   draws).  MEASURE (the measure of doc/design-vfio-copyout.md):
#   the same held through vm_d0, the stand-in for dom0, at WIRE, on
#   DISK made by regress/Makefile's measure-volume: browsers (M2: the
#   page's three phases, or PHASES, a list of them, REPS runs, default
#   3, of each of BROWSERS, default firefox chromium, RUN_MS each,
#   default 8000), webgl (M1:
#   its WebGL phase alone, RUN_MS default 40000), idle (M3: foot with a
#   blinking cursor for IDLE_S, default 660) or stall (M4: vm_color_client
#   -i beside the page's heavy phase, HEAVY its loops, default 400, for
#   RUN_MS, default 60000); wire.log holds all, measure.log what it says,
#   host.log the host's lines.
#   sudo sh regress/vfio_start.sh gfxvm|ref <outdir>: the gfx VM's rows
#   (doc/design-gfx-vm.md, decision 56), MEASURE and WIRE as above,
#   DISK, KERNEL (default the index's guest-std), and GFX: dom0's
#   vmm-gfx for the slots (gfxvm), or the baseline's, dom0's vmm-gfx of
#   an older tree, which serves Venus (ref).
#   sh regress/vfio_start.sh none <outdir>: M5's leg, as the user.
set -u
DEV=${1:?pci address}
OUT=${2:?outdir}
ME=vfio_start.sh
INIT=${INIT:-pci_client}
NEED="vfio_start $INIT vm_wire_test ${MEASURE:+vm_d0}"

# The measure's parts (doc/design-vfio-copyout.md, "The measure"): the
# guest's log, the pages run in the session, what vm_d0 is told and what
# the run says.  D0DIR holds the page and its settings, TMPB the
# browsers' profiles: the guest root's, or the host's (none, below).
LOG=$OUT/wire.log
D0DIR=/usr/share/vm_d0
TMPB=/tmp

# The lines in LOG that match $1, counted: 0 when there is no LOG yet.
seen() {
	_n=$(grep -c -- "$1" "$LOG" 2>/dev/null)
	echo "${_n:-0}"
}

# Until $2 lines in LOG match $1, at most $3 seconds: 0, or 1 at the end.
await() {
	_t=0
	while [ "$(seen "$1")" -lt "$2" ]; do
		_t=$((_t + 1))
		[ "$_t" -le $(($3 * 2)) ] || return 1
		sleep 0.5
	done
}

# The command that runs browser $1 on the page with hash $3, its profile
# and its tag $2, in the guest: closed by the page, or by its timeout,
# which is before page_run stops waiting for it.
browser() {
	_u="file://$D0DIR/vm_d0.html#$3&tag=$2"
	case $1 in
	firefox) echo "cp -r $D0DIR/ff $TMPB/$2; HOME=$TMPB/$2 exec timeout" \
	    "280 firefox --kiosk --no-remote --profile $TMPB/$2 '$_u'" ;;
	chromium) echo "HOME=$TMPB/$2 CHROME_FLAGS=\"\$(cat" \
	    "$D0DIR/chromium)\" exec timeout 280 chromium" \
	    "--user-data-dir=$TMPB/$2 '$_u'" ;;
	esac
}

# One run of the page: the record started again, browser $1 with tag $2
# and hash $3, waited for; then, for each phase it said, the stand-in's
# count of the frames it showed.
page_run() {
	echo mark
	echo "spawn $(browser "$1" "$2" "$3")"
	if ! await "BENCH $2 done" 1 "${4:-300}"; then
		say "$2: the page did not finish" >&2
		return
	fi
	sleep 3
	grep -- "BENCH $2 phase " "$LOG" | sed 's/.*BENCH /BENCH /; s/".*//' |
	    while read -r _ _ _ name _ _ _ _ _ _ _ _ _ c0 _ c1 _ span _; do
		echo "count $2/$name $c0 $c1 $span"
	done
}

# What vm_d0 is told, a line at a time, as the guest goes: its stdout is
# vm_d0's stdin, so what it says goes to stderr.
measure_feed() {
	echo "$WIRE"
	await 'WIRE OUTPUT_SIZE' 1 300 || { echo; return; }
	await 'entering event loop' 1 120 || { echo; return; }
	sleep 2
	# The guest's stack and memory; on the host (none) neither.
	if [ -z "${HOSTRUN:-}" ]; then
		echo "spawn gl_probe"
		echo "spawn while sleep 2; do grep MemAvailable /proc/meminfo;" \
		    "done"
	fi
	case $MEASURE in
	browsers|webgl)
		[ "$MEASURE" = webgl ] &&
		    _h="phases=webgl&run=${RUN_MS:-40000}" ||
		    _h="${PHASES:+phases=$PHASES&}run=${RUN_MS:-8000}"
		_r=1
		while [ "$_r" -le "${REPS:-3}" ]; do
			for _b in ${BROWSERS:-firefox chromium}; do
				page_run "$_b" "$(echo "$_b" |
				    cut -c1-2)$_r${TAGX:-}" "$_h"
			done
			_r=$((_r + 1))
		done ;;
	idle)
		echo "spawn foot -o cursor.blink=yes"
		sleep "${IDLE_S:-660}" ;;
	stall)
		echo "spawn vm_color_client -i"
		sleep 5
		page_run firefox st1 \
		    "phases=heavy&run=${RUN_MS:-60000}&heavy=${HEAVY:-400}" ;;
	*)	say "MEASURE=$MEASURE: browsers, webgl, idle or stall" >&2 ;;
	esac
	sleep 2
	echo
}

# What the run says, out of LOG: the stand-in's counts beside the page's
# own numbers, each copy-out line after the page's last event, the
# guest's memory, the stack, and the host's lines.
measure_sum() {
	awk -v size="$WIRE" '
	/BENCH [a-z0-9]+ (start|phase|done)/ {
		s = $0; sub(/.*BENCH /, "", s); sub(/".*/, "", s)
		split(s, f, " ")
		cur = f[1]; ev = f[2] (f[2] == "phase" ? " " f[3] : "")
		if (f[2] == "phase")
			page[f[1] "/" f[3]] = "page fps " f[5] " p99 " f[9] \
			    " over20 " f[11]
		if (f[2] == "start") print "start", cur, f[3]
		n = 0; next
	}
	/BENCH [a-z0-9]+ renderer / {
		s = $0; sub(/.*BENCH /, "", s); sub(/".*/, "", s)
		print s; next
	}
	/^WIRE D0 COUNT / {
		s = $0; sub(/^WIRE D0 COUNT [^ ]* /, "", s)
		print "cell", size, $4 ":", page[$4] ",", s; next
	}
	/copy-out: [0-9]+ frames/ {
		s = $0; sub(/.*copy-out: /, "", s)
		print "copy", (cur == "" ? "-" : cur), "after", \
		    (ev == "" ? "-" : ev), "#" (++n) ":", s; next
	}
	/copy-out: a read 1 s late/ { print "late", cur, ev; next }
	/vm_color_client: [0-9]+ callbacks/ {
		s = $0; sub(/.*vm_color_client: /, "", s); print "client", s
		next
	}
	/MemAvailable:/ {
		s = $0; sub(/.*MemAvailable: */, "", s); v = s + 0
		if (min == "" || v < min) min = v; next
	}
	/MemTotal:|Out of memory|oom-kill|Killed process/ { print "mem", $0 }
	/WIRE D0 GL / || /Using OpenGL ES/ || /EGL vendor/ || /GL_RENDERER: / || \
	    /renderer gles2/ || /NVRM: loading/ { print "stack", $0 }
	END { print "least MemAvailable", min, "kB" }
	' "$LOG"
}

# The measure, vm_d0 run as "$@" with what measure_feed says on its
# stdin: wire.log, measure.log, and the host's lines in host.log.  1 when
# vm_d0 ended by an error or, where pages run, no page was counted.
measure_run() {
	[ -n "${WIRE:-}" ] || { say "MEASURE needs WIRE"; exit 2; }
	say "measure $MEASURE at $WIRE: load $(cut -d' ' -f1-3 /proc/loadavg)"
	dmesg_at=$(dmesg 2>/dev/null | wc -l)
	rm -f "$LOG"	# the feed reads it before the redirect makes it
	measure_feed | timeout 7200 "$@" > "$LOG" 2>&1
	rc=$?
	counts=$(seen '^WIRE D0 COUNT')
	say "measure: exit $rc, $counts counts," \
	    "$(seen 'copy-out: [0-9]* frames') copy lines"
	measure_sum > "$OUT/measure.log"
	dmesg 2>/dev/null | tail -n +$((dmesg_at + 1)) |
	    grep -E 'AER|DPC|DMAR|vfio|Xid' > "$OUT/host.log"
	say "host: $(wc -l < "$OUT/host.log") AER, DPC, DMAR or vfio lines"
	[ "$rc" -eq 0 ] && { [ "$MEASURE" = idle ] || [ "$counts" -gt 0 ]; }
}

REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILDDIR:-$REPO/build}

# This box's first render node on i915 or xe, or nothing.
render_node() {
	for _r in /sys/class/drm/renderD*; do
		case $(basename "$(readlink "$_r/device/driver")") in
		i915|xe) echo "/dev/dri/$(basename "$_r")"; return ;;
		esac
	done
}

if [ "$DEV" = gfxvm ] || [ "$DEV" = ref ]; then
	# The gfx VM's rows (doc/design-gfx-vm.md, decision 56), as root:
	# one client VM, the tree's guest-std (KERNEL, default the index's)
	# on DISK, made by regress/Makefile's measure-volume, on Venus, held
	# through vm_d0 at WIRE with MEASURE run in it, as above.  gfxvm:
	# through the gfx VM as the monitor starts it (trunk_bench -M, GFX
	# dom0's vmm-gfx for its slots).  ref, the baseline: GFX the
	# reference build, Venus on the host's render node with no hop, a
	# bench's run alone.
	say() { echo "$ME: $*" | tee -a "$OUT/run.log"; }
	mkdir -p "$OUT" && : > "$OUT/run.log"
	[ "$(id -u)" -eq 0 ] || { say "$DEV: run as root"; exit 2; }
	node=$(render_node)
	[ -n "$node" ] || { say "$DEV: no Intel render node"; exit 2; }
	KERNEL=${KERNEL:-$BUILD/kernel/$(awk '$1 == "guest-std" \
	    { print $4; exit }' "$BUILD/kernel/index" 2>/dev/null)}
	[ -n "${MEASURE:-}" ] && [ -f "${DISK:-}" ] && [ -f "$KERNEL" ] &&
	    [ -x "$BUILD/regress/vm_d0" ] || { say "$DEV: MEASURE, DISK" \
	    "(make -C regress measure-volume), KERNEL, make -C regress" \
	    "vm_d0"; exit 2; }
	CLIENT="\"$BUILD/regress/vm_d0\" -s -H -G venus -R 9"
	CLIENT="$CLIENT -K \"$KERNEL\" -D \"$DISK\""
	say "$DEV: guest $(basename "$KERNEL"), disk $DISK, node $node"
	[ -x "${GFX:-}" ] && [ -x "$BUILD/regress/trunk_bench" ] &&
	    [ -x "$BUILD/regress/vgfx_fake" ] || { say "$DEV: GFX (a" \
	    "vmm-gfx), trunk_bench, vgfx_fake"; exit 2; }
	say "$DEV: vmm-gfx $GFX $(sha256sum < "$GFX" | cut -c1-16)"
	if [ "$DEV" = gfxvm ]; then
		measure_run "$BUILD/regress/trunk_bench" -v \
		    "$BUILD/vmm/swm-vmm" -M "$GFX" -N "$node" run "$CLIENT"
		exit $?
	fi
	# Its root: the render node alone, as test_vm_gpu.sh's leg 7, from
	# a directory of its own: a user namespace's root has no right to
	# an OUT another user owns.
	X=$(mktemp -d /tmp/vgfx.XXXXXX) || exit 2
	trap 'rm -rf "$X"' EXIT
	: > "$X/node"
	cat > "$X/gfx.sh" <<-EOF
		set -e
		mount --make-rprivate /
		mount --bind "$node" "$X/node"
		mount -t tmpfs none /dev/dri
		: > "$node"
		mount --bind "$X/node" "$node"
		mount -t tmpfs -o ro none /proc
		exec "$GFX" -G venus -R 3 -n bench
	EOF
	measure_run "$BUILD/regress/vgfx_fake" -g "unshare -Urm sh $X/gfx.sh" \
	    -R 9 sh -c "$CLIENT"
	exit $?
fi

if [ "$DEV" = none ]; then
	# No card and no root.  SESSION, a compositor
	# (the tree's scrotwmd, or an older build), runs on the host's Intel
	# GPU through the none driver (vm_wire_test -C) in a runtime
	# directory of its own; DISPLAY and the D-Bus session are not passed,
	# so a browser it spawns reaches nothing of the desktop.  The page
	# and its settings come from regress/Makefile's measure-files.
	say() { echo "$ME: $*" | tee -a "$OUT/run.log"; }
	mkdir -p "$OUT" && : > "$OUT/run.log"
	[ "$(id -u)" -ne 0 ] || { say "none: run as the user"; exit 2; }
	[ -n "${MEASURE:-}" ] && [ -x "${SESSION:-}" ] &&
	    [ -x "$BUILD/regress/vm_d0" ] &&
	    [ -f "$BUILD/regress/vm_d0.files/vm_d0.html" ] || { say "none:" \
	    "MEASURE, SESSION (a compositor), make -C regress vm_d0" \
	    "measure-files"; exit 2; }
	node=$(render_node)
	[ -n "$node" ] || { say "none: no Intel render node"; exit 2; }
	X=$(mktemp -d /tmp/vm_d0.XXXXXX) || exit 2
	trap 'rm -rf "$X"' EXIT
	# Short paths: a spawn's command is at most 256 bytes.
	ln -s "$BUILD/regress/vm_d0.files" "$X/d" || exit 2
	D0DIR=$X/d
	TMPB=$X
	HOSTRUN=1
	measure_run env -u DISPLAY -u WAYLAND_DISPLAY \
	    -u DBUS_SESSION_BUS_ADDRESS -u LD_PRELOAD XDG_RUNTIME_DIR="$X" \
	    HOME="$X" WLR_RENDER_DRM_DEVICE="$node" "$BUILD/regress/vm_d0" \
	    -s -H -C "$SESSION"
	exit $?
fi

. "$(dirname "$0")/ada_hold.sh"
KVER=${KVER:-7.2.9_1}
KERNEL=${KERNEL:-/boot/vmlinuz-$KVER}
VMM=$BUILD/vmm/swm-vmm
[ -x "$VMM" ] || { echo "$ME: no $VMM (make vmm)" >&2; exit 2; }

ada_take

# M4.  The root port above the card, and the IOMMU unit that serves it.
port=$(basename "$(dirname "$(readlink -f "$SYS")")")
{
	echo "port $port"
	lspci -vvv -s "$port" | grep -E 'Express \(|SltCap|HotPlug|RootCtl' |
	    sed 's/^[[:space:]]*//'
	lspci -vvv -s "$port" | grep -cE 'Advanced Error Reporting' |
	    sed 's/^/aer_capability /'
	lspci -vvv -s "$port" | grep -cE 'Downstream Port Containment' |
	    sed 's/^/dpc_capability /'
	grep -h '_OSC' /var/log/dmesg.log 2>/dev/null | sed 's/^/boot /'
	echo "allow_unsafe_interrupts" \
	    "$(cat /sys/module/vfio_iommu_type1/parameters/allow_unsafe_interrupts)"
	echo "irq_injection_lines" \
	    "$( (dmesg; cat /var/log/dmesg.log 2>/dev/null) |
	    grep -c 'IRQ injection')"
	for u in /sys/class/iommu/*; do
		[ -e "$u/devices/$DEV" ] || continue
		e=$(cat "$u/intel-iommu/ecap")
		echo "iommu $(basename "$u") ecap $e" \
		    "snoop_control $(( (0x$e >> 7) & 1 ))"
	done
} > "$OUT/m4.log" 2>&1
say "M4: $(wc -l < "$OUT/m4.log") lines in m4.log"

# M6.  INIT, pci_client by default, as the guest's /init, alone.
if [ -z "${INITRD:-}" ]; then
	rm -rf "$OUT/initrd" && mkdir -p "$OUT/initrd"
	cp "$BUILD/regress/$INIT" "$OUT/initrd/init"
	(cd "$OUT/initrd" && echo init | cpio -o -H newc 2>/dev/null) \
	    > "$OUT/initrd.cpio"
	INITRD=$OUT/initrd.cpio
fi
ada_vfio
say "on vfio-pci: driver $(driver), reset_method" \
    "$(cat "$SYS/reset_method")"
# Step 21's measure (doc/design-vfio-copyout.md, "The measure"): the
# guest held through vm_d0, the stand-in for dom0, at the size WIRE, and
# what MEASURE names run in it.  The guest's root is DISK's, made by
# regress/Makefile's measure-volume, with the page and vm_color_client.
if [ -n "${MEASURE:-}" ]; then
	[ -n "${DISK:-}" ] || { say "MEASURE needs DISK"; exit 2; }
	measure_run "$BUILD/regress/vm_d0" -s -H -K "$KERNEL" -I "$INITRD" \
	    -V $DEV -D "$DISK"
	exit $?
fi
if [ -n "${WIRE:-}" ]; then
	# The guest held through the wire, as dom0 would hold it: an output
	# size of WIRE, its frames read for WIRE_S seconds, then let go.
	{ echo "$WIRE"; if [ -n "${WIRE_SPAWN:-}" ]; then sleep 5;
	    echo "spawn $WIRE_SPAWN"; fi; sleep "${WIRE_S:-30}"; echo; } |
	    timeout $((${WIRE_S:-30} + 120)) "$BUILD/regress/vm_wire_test" \
	    -s -H -K "$KERNEL" -I "$INITRD" -V $DEV ${DISK:+-D "$DISK"} \
	    > "$OUT/wire.log" 2>&1
	say "wire: exit $?, $(grep -c '^WIRE FRAME' "$OUT/wire.log") frames," \
	    "$(grep '^WIRE LAST FRAME' "$OUT/wire.log")"
	exit 0
fi
"$BUILD/regress/vfio_start" -n "${RUNS:-10}" ${GUEST_S:+-t "$GUEST_S"} \
    ${DISK:+-d "$DISK"} "$VMM" $DEV \
    "$KERNEL" "$INITRD" > "$OUT/m6.log" 2>&1
say "M6: exit $?, $(grep '^verdict' "$OUT/m6.log")"
exit 0
