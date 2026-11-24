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
# test_vm_boot -- swmtool vm end to end: a small guest from its YAML under
# qemu (KVM when kvm's group may, else TCG) and runit.  The guest is this
# host's kernel and vm_guest_init, the modules it needs unpacked beside
# it; its disk counts its boots.  All of it in mount, PID and net
# namespaces of the test's own: tmpfs over /etc/sv, /var/lib, /var/log
# (the services' svlogd) and /run, an overlay on /etc, a vm user in a
# passwd and group bound over the host's, the test's own runsvdir on
# /var/service, this tree's swmtool, copied, as the installed one (a
# tmpfs on /usr/local/bin), which the services run.  The host's files,
# services and network are not touched; the guests' networks are qemu's
# user mode and a bridge of the test's own.
#
#   start      swmtool vm start: up, its pid qemu's (vm-t1), its own uid,
#	       not the vm user's
#   ids        t1's disk, the vm user's (a VM from before its ids), its
#	       own ids' from its start; t2 up beside it, its own: t1's uid
#	       reads neither t2's disk nor its run directory
#   list       name, state up, that pid, an uptime; not root the same:
#	       runsv's ok every user's to open, its status to read
#   top        t1's row: up, its CPU%, RSS, disk rates (QMP), net "-" (user
#	       net, no tap), uptime; the VMs down a row of "-"; q leaves,
#	       the terminal as it was; not root: t1 up
#   console    a line to the guest and its answer back; Ctrl-] leaves
#	       on a terminal (script): raw, the terminal as it was after;
#	       closed by the VM's stop: said, the terminal as it was
#	       a terminal that takes nothing: a TERM still ends it
#	       a symlink t1's uid swaps in for a root-only socket: refused
#	       hung up, its buffer full (vm_con_drain, no qemu): read to EOF,
#	       every byte on the terminal
#   restart    powered down, up again: a new pid, a second boot
#   crash      qemu killed: runit starts it again, a new pid
#   stop       QMP system_powerdown: the guest says its power button,
#	       qemu ends; list says down
#   temp       --temp: up as temp, the guest writes, the disk after it as
#	       before, its service gone after it stops
#   refused    a YAML with a map under a key: file:line, nothing started
#   lan0       a bridge in the test's net namespace, t3 with a bridge
#	       netdev and its own MAC: its tap swmq1234030 made by the run
#	       step, as root, a port of lan0, qemu given its fd (tap,id=n0,
#	       fd=N, no bridge word), the tap no user's (owner -1, not
#	       persistent), the guest's DHCP lease from dhcp_serve on
#	       lan0; top's t3 row its tap's rx and tx rates, not "-"
#   notap      a user not root, nobody and the vm user, gets no tap:
#	       t3's held by qemu refused, a new one refused, and a setuid
#	       qemu-bridge-helper (when there) refuses lan0 with no
#	       bridge.conf
#   tapname    t4, a MAC ending as t3's: its tap's name t3's, held: the
#	       start refused, said; t3's tap kept
#   runit      fill's 06-vm.sh, as the box's stage 3 runs it: control/t's
#	       QMP system_powerdown, the guest's power button, qemu ended
#	       by it, no TERM; down
#   enable     enable: no down file, nothing started, list's boot on; a
#	       fresh runsvdir, as a boot: t1 enabled starts, t2 enabled
#	       then disabled does not, boot off; disable: down again; a
#	       YAML with snapshot refused
#
# usage: sh test_vm_boot.sh [builddir]  (root)

set -u

B="${1:-../build/regress}"
case "$B" in /*) ;; *) B="$PWD/$B" ;; esac
# The builddir's swmtool: B is its regress/.
SWMTOOL="$(dirname "$B")/installer/swmtool"
KV=$(uname -r)
KERNEL=/boot/vmlinuz-$KV
VMUID=64123
VD=/var/lib/scrotwmos/vm
HELPER=/usr/libexec/qemu-bridge-helper

# Wait till the serial log says the guest's ready line, n of them.
ready() {
	_i=0
	while [ "$_i" -lt 600 ]; do
		_n=$(cat /run/vm/t1/serial.log 2>/dev/null |
		    grep -c "vm_guest_init: ready")
		[ "$_n" -ge "${1:-1}" ] && return 0
		sleep 0.1
		_i=$((_i + 1))
	done
	return 1
}

# A VM's ids, the start of its line in /etc/subuid: one number.
ids() {
	sed -n "s/^-vm-$1:\([0-9]*\):65536$/\1/p" /etc/subuid
}

# The pid list gives t1.
pid_of() {
	"$SWMTOOL" vm list | awk '$1 == "t1" { print $3 }'
}

# The namespaces' half: each result a KEY=value line in $W/res.
if [ "${2:-}" = inner ]; then
	W=$3
	R=$W/res
	mount --make-rprivate /
	# sysfs this net namespace's: lan0 and t3's tap in /sys/class/net
	mount -t sysfs sysfs /sys
	# /etc an overlay, its writes the test's: /etc/qemu/bridge.conf
	mkdir -p "$W/etc.up" "$W/etc.work"
	mount -t overlay overlay -o lowerdir=/etc,upperdir="$W/etc.up",workdir="$W/etc.work" /etc
	mount -t tmpfs tmpfs /run
	mount -t tmpfs tmpfs /etc/sv
	mount -t tmpfs tmpfs /var/lib
	mount -t tmpfs tmpfs /var/log
	mount -t tmpfs -o mode=755 tmpfs /usr/local/bin
	cp "$W/swmtool" /usr/local/bin/swmtool
	SWMTOOL=/usr/local/bin/swmtool
	mkdir -p /run/runit/runsvdir/current "$VD"
	cp /etc/passwd "$W/passwd"
	cp /etc/group "$W/group"
	echo "vm:x:$VMUID:$VMUID::$VD:/sbin/nologin" >> "$W/passwd"
	echo "vm:x:$VMUID:" >> "$W/group"
	sed -i 's/^\(kvm:[^:]*:[0-9]*:\)\(.*\)$/\1\2,vm/; s/^\(kvm:[^:]*:[0-9]*:\),vm$/\1vm/' \
	    "$W/group"
	mount --bind "$W/passwd" /etc/passwd
	mount --bind "$W/group" /etc/group
	cp "$KERNEL" "$VD/bzImage"
	cp "$W/guest.cpio" "$VD/guest.cpio"
	dd if=/dev/zero of="$VD/t1.img" bs=1M count=4 2>/dev/null
	chown "$VMUID:$VMUID" "$VD/t1.img"
	cat > "$VD/t1.yaml" <<-EOF
	# test_vm_boot's guest
	machine: q35
	accel: [kvm, tcg]
	m: 256
	kernel: $VD/bzImage
	initrd: guest.cpio
	append: console=ttyS0 panic=-1
	display: none
	serial: file:/run/vm/t1/serial.log
	drive: file=t1.img,format=raw,if=virtio
	netdev: user,id=n0
	device: virtio-net-pci,netdev=n0,romfile=
	no-reboot:
	EOF
	printf 'm: 256\ndrive:\n  file: t1.img\n' > "$VD/bad.yaml"
	printf 'm: 256\nsnapshot:\n' > "$VD/tmp.yaml"
	sed 's/t1/t2/g' "$VD/t1.yaml" > "$VD/t2.yaml"
	cp "$VD/t1.img" "$VD/t2.img"
	chown "$VMUID:$VMUID" "$VD/t2.img"
	sed 's/t1/t3/g; s/^append: .*/& dhcp/; s/^netdev: .*/netdev: bridge,id=n0,br=lan0/; s/^device: .*/device: virtio-net-pci,netdev=n0,mac=52:54:00:12:34:03,romfile=/' \
	    "$VD/t1.yaml" > "$VD/t3.yaml"
	cp "$VD/t1.img" "$VD/t3.img"
	chown "$VMUID:$VMUID" "$VD/t3.img"
	PATH=/usr/bin:/usr/sbin:/bin:/sbin runsvdir -P /var/service \
	    > "$W/runsvdir.log" 2>&1 &
	RSD=$!

	# start
	"$SWMTOOL" vm start t1 > "$W/start.out" 2>&1
	echo "START=$?" >> "$R"
	P=$(pid_of)
	echo "PID=$P" >> "$R"
	echo "COMM=$(cat "/proc/$P/comm" 2>/dev/null)" >> "$R"
	echo "QUID=$(awk '/^Uid:/ { print $2 }' "/proc/$P/status")" >> "$R"
	echo "T1ID=$(ids t1)" >> "$R"
	echo "T1IMG=$(stat -c %u:%g "$VD/t1.img")" >> "$R"
	"$SWMTOOL" vm list > "$W/list1.out" 2>&1
	# not root: the same as root, by runsv's ok (sv_supervise_open)
	setpriv --reuid=65534 --regid=65534 --clear-groups "$SWMTOOL" vm list \
	    > "$W/listnr.out" 2>&1
	ready 1 && echo "READY1=yes" >> "$R"

	# two VMs, each its own ids: t2 up beside t1; t1's uid reaches
	# neither t2's disk nor its run directory, t2's its own
	"$SWMTOOL" vm start t2 > "$W/start2.out" 2>&1
	echo "T2START=$?" >> "$R"
	T1ID=$(ids t1)
	T2ID=$(ids t2)
	echo "T2ID=$T2ID" >> "$R"
	setpriv --reuid="$T1ID" --regid="$T1ID" --clear-groups \
	    cat "$VD/t2.img" > /dev/null 2>&1 || echo "T1T2DISK=no" >> "$R"
	setpriv --reuid="$T1ID" --regid="$T1ID" --clear-groups \
	    ls /run/vm/t2 > /dev/null 2>&1 || echo "T1T2RUN=no" >> "$R"
	setpriv --reuid="$T2ID" --regid="$T2ID" --clear-groups \
	    ls /run/vm/t2/qmp > /dev/null 2>&1 && echo "T2T2RUN=yes" >> "$R"
	"$SWMTOOL" vm stop t2 > "$W/stop2a.out" 2>&1
	rm -rf /run/vm/t2

	# top: t1's row with its numbers, the others down; q leaves, the
	# terminal as it was
	{ sleep 4; printf q; sleep 0.5; } |
	    timeout 30 script -qec "stty -g > $W/tty4; $SWMTOOL vm top;
	    echo \$? > $W/toprc; stty -g > $W/tty5" /dev/null \
	    > "$W/top.out" 2>&1
	# not root: t1 up, as list says it
	{ sleep 3; printf q; sleep 0.5; } |
	    timeout 30 setpriv --reuid=65534 --regid=65534 --clear-groups \
	    script -qec "$SWMTOOL vm top" /dev/null > "$W/topnr.out" 2>&1

	# console: a line there and back, then Ctrl-]
	{ sleep 0.5; printf 'ping\n'; sleep 2; printf '\035'; } |
	    timeout 30 "$SWMTOOL" vm console t1 > "$W/con.out" \
	    2> "$W/con.err"
	echo "CON=$?" >> "$R"
	# on a terminal: raw, and as it was after Ctrl-]
	{ sleep 0.5; printf "ping\r"; sleep 2; printf "\035"; sleep 0.5; } |
	    timeout 30 script -qec "stty -g > $W/tty0; $SWMTOOL vm console t1;
	    stty -g > $W/tty1" /dev/null > "$W/con3.out" 2>&1
	# a terminal that takes nothing: the guest's echo fills it in 10 s,
	# then a TERM ends the relay (no write waits outside its poll)
	mkfifo "$W/stuck"
	sleep 30 < "$W/stuck" &
	H=$!
	yes ping | timeout --preserve-status -k 5 10 "$SWMTOOL" vm console t1 > "$W/stuck" \
	    2> "$W/stuck.err"
	echo "STUCK=$?" >> "$R"
	kill "$H" 2> /dev/null
	wait "$H" 2> /dev/null

	# a symlink t1's uid swaps into /run/vm/t1 for a root-only socket:
	# root's connect, under t1's fs ids, refused; the link to a socket
	# t1's uid may reach connects
	mkdir -m 700 /run/vmroot
	mv /run/vm/t1/console /run/vmroot/console
	setpriv --reuid="$(ids t1)" --regid="$(ids t1)" --clear-groups \
	    ln -s /run/vmroot/console /run/vm/t1/console
	{ sleep 0.5; printf '\035'; } | timeout 10 "$SWMTOOL" vm console t1 \
	    > /dev/null 2> "$W/swap.err"
	echo "SWAP=$?" >> "$R"
	chmod 711 /run/vmroot
	{ sleep 0.5; printf '\035'; } | timeout 10 "$SWMTOOL" vm console t1 \
	    > /dev/null 2> "$W/swap2.err"
	echo "SWAP2=$?" >> "$R"
	rm -f /run/vm/t1/console
	mv /run/vmroot/console /run/vm/t1/console
	rmdir /run/vmroot

	# restart: down by its power button, up again
	rm -f /run/vm/t1/serial.log
	"$SWMTOOL" vm restart t1 > "$W/restart.out" 2>&1
	echo "RESTART=$?" >> "$R"
	echo "PID2=$(pid_of)" >> "$R"
	ready 1 && echo "READY2=yes" >> "$R"

	# crash: runit starts it again
	rm -f /run/vm/t1/serial.log
	kill -KILL "$(pid_of)"
	_i=0
	while [ "$_i" -lt 100 ]; do
		_p=$(pid_of)
		case $_p in ''|-|"$(sed -n 's/^PID2=//p' "$R")") ;;
		*) break ;;
		esac
		sleep 0.1
		_i=$((_i + 1))
	done
	echo "PID3=$(pid_of)" >> "$R"
	ready 1 && echo "READY3=yes" >> "$R"

	# stop
	"$SWMTOOL" vm stop t1 > "$W/stop.out" 2>&1
	echo "STOP=$?" >> "$R"
	cp /run/vm/t1/serial.log "$W/serial1.log" 2>/dev/null
	"$SWMTOOL" vm list > "$W/list2.out" 2>&1
	head -c 16 "$VD/t1.img" | tr -d '\0' > "$W/disk1"
	sha256sum < "$VD/t1.img" > "$W/sha1"

	# temp
	rm -f /run/vm/t1/serial.log
	"$SWMTOOL" vm start --temp t1 > "$W/temp.out" 2>&1
	echo "TEMP=$?" >> "$R"
	"$SWMTOOL" vm list > "$W/list3.out" 2>&1
	[ -L /var/service/vm-t1.temp ] && echo "TEMPLINK=yes" >> "$R"
	ready 1 && echo "READY4=yes" >> "$R"
	{ sleep 0.5; printf 'ping\n'; sleep 2; printf '\035'; } |
	    timeout 30 "$SWMTOOL" vm console t1 > "$W/con2.out" 2>/dev/null
	# a console the VM's stop closes: the terminal as it was
	sleep 8 | timeout 30 script -qec "stty -g > $W/tty2;
	    $SWMTOOL vm console t1; stty -g > $W/tty3" /dev/null \
	    > "$W/con4.out" 2>&1 &
	C=$!
	sleep 1
	"$SWMTOOL" vm stop t1 > "$W/stop2.out" 2>&1
	wait "$C"
	echo "STOP2=$?" >> "$R"
	_i=0
	while [ -L /var/service/vm-t1.temp ] && [ "$_i" -lt 100 ]; do
		sleep 0.1
		_i=$((_i + 1))
	done
	[ -L /var/service/vm-t1.temp ] || echo "TEMPGONE=yes" >> "$R"
	sha256sum < "$VD/t1.img" > "$W/sha2"
	"$SWMTOOL" vm list > "$W/list4.out" 2>&1

	# the relay's read to EOF after a hang up, no qemu: vm_con_drain
	# listens on tb's console, its stdout a pipe already full, sends
	# more than the relay's buffer and closes; every byte on stdout
	mkdir -p /run/vm/tb
	chown "$VMUID:$VMUID" /run/vm/tb
	timeout 30 "$B/vm_con_drain" /run/vm/tb/console "$SWMTOOL" tb \
	    > "$W/drain.out" 2> "$W/drain.err"
	echo "DRAIN=$?" >> "$R"

	# refused
	"$SWMTOOL" vm start bad > "$W/bad.out" 2>&1
	echo "BAD=$?" >> "$R"
	[ -e /etc/sv/vm-bad ] || [ -e /var/service/vm-bad ] ||
	    echo "BADNONE=yes" >> "$R"

	# lan0: a bridge in this net namespace, t3's tap the run step's,
	# the guest's lease from dhcp_serve on lan0; no bridge.conf
	rm -f /etc/qemu/bridge.conf
	{
		ip link set lo up
		ip link add lan0 type bridge && ip link set lan0 up &&
		    echo "BRIDGE=yes" >> "$R"
		"$B/dhcp_serve" lan0 ok 3600 90 > "$W/serve.log" 2>&1 &
		DS=$!
		rm -f /run/vm/t3/serial.log
		"$SWMTOOL" vm start t3 > "$W/start3.out" 2>&1
		echo "BRSTART=$?" >> "$R"
		_i=0
		while [ "$_i" -lt 600 ] && ! grep -aqs "vm_guest_init: lease" \
		    /run/vm/t3/serial.log; do
			sleep 0.1
			_i=$((_i + 1))
		done
		cp /run/vm/t3/serial.log "$W/serial3.log" 2>/dev/null
		echo "BRIF=$(ip -o link show master lan0 2>/dev/null |
		    awk -F': ' '{ printf "%s", $2 }')" >> "$R"
		_q=$(pgrep -f 'qemu-system.*process=vm-t3' | head -1)
		tr '\0' ' ' < "/proc/$_q/cmdline" > "$W/cmd3" 2>/dev/null
		echo "TAPOWNER=$(cat /sys/class/net/swmq1234030/owner \
		    2>/dev/null)" >> "$R"
		echo "TAPFLAGS=$(cat /sys/class/net/swmq1234030/tun_flags \
		    2>/dev/null)" >> "$R"
		# notap: nobody and the vm user, t3's tap and a new one
		# tap_hold holding a tap waits for its timeout (124).
		for _u in 65534 "$VMUID"; do
			setpriv --reuid="$_u" --regid="$_u" --clear-groups \
			    timeout 2 "$B/tap_hold" swmq1234030 \
			    >> "$W/notap.out" 2>&1
			[ $? = 124 ] && echo "NOTAP_HELD=$_u" >> "$R"
			setpriv --reuid="$_u" --regid="$_u" --clear-groups \
			    timeout 2 "$B/tap_hold" swmq9999990 \
			    >> "$W/notap.out" 2>&1
			[ $? = 124 ] && echo "NOTAP_NEW=$_u" >> "$R"
		done
		if [ -u "$HELPER" ]; then
			setpriv --reuid=65534 --regid=65534 --clear-groups \
			    "$HELPER" --br=lan0 --fd=3 3<> /dev/null \
			    > "$W/helper.out" 2>&1
			echo "HELPERRC=$?" >> "$R"
		fi
		# t4: a hand-set MAC ending as t3's (12:34:03), its tap's name
		# t3's, held by t3's qemu: the start refused, said; t3's tap
		# kept, still lan0's
		sed 's/t3/t4/g; s/mac=52:54:00:12:34:03/mac=02:00:00:12:34:03/' \
		    "$VD/t3.yaml" > "$VD/t4.yaml"
		"$SWMTOOL" vm start t4 > "$W/start4.out" 2>&1
		echo "T4START=$?" >> "$R"
		"$SWMTOOL" vm stop t4 > /dev/null 2>&1
		grep -rqs "swmq1234030: running VM's tap" /var/log/vm-t4 &&
		    echo "T4SAID=yes" >> "$R"
		ip -o link show master lan0 2>/dev/null | grep -q swmq1234030 &&
		    echo "T3TAPKEPT=yes" >> "$R"
		"$SWMTOOL" vm rm t4 > /dev/null 2>&1
		# top: t3's row, its tap's rates
		{ sleep 3; printf q; sleep 0.5; } |
		    timeout 30 script -qec "$SWMTOOL vm top" /dev/null \
		    > "$W/top3.out" 2>&1
		"$SWMTOOL" vm stop t3 > "$W/stop3.out" 2>&1
		kill "$DS" 2> /dev/null
		wait "$DS" 2> /dev/null
	}

	# runit's TERM from fill's 06-vm.sh, run as the box's stage 3 runs
	# it: control/t's power button, qemu ended by the guest, no TERM
	rm -f /run/vm/t1/serial.log
	"$SWMTOOL" vm start t1 > "$W/start5.out" 2>&1
	ready 1 && echo "READY5=yes" >> "$R"
	# The run's and control/t's lines, qemu's too: the service's log.
	_l=$(wc -l < /var/log/vm-t1/current 2>/dev/null || echo 0)
	sh "$W/06-vm.sh" > "$W/svstop.out" 2>&1
	echo "SVSTOP=$?" >> "$R"
	cp /run/vm/t1/serial.log "$W/serial5.log" 2>/dev/null
	sleep 1
	tail -n +$((_l + 1)) /var/log/vm-t1/current 2>/dev/null |
	    sed 's/^[^ ]* //' > "$W/svstop.log"
	"$SWMTOOL" vm list > "$W/list6.out" 2>&1

	# enable, disable
	"$SWMTOOL" vm enable t1 > "$W/enable.out" 2>&1
	echo "ENABLE=$?" >> "$R"
	[ -e /etc/sv/vm-t1/down ] || echo "NODOWN=yes" >> "$R"
	sleep 1
	"$SWMTOOL" vm list > "$W/list5.out" 2>&1
	# a boot: t2 enabled then disabled, a fresh runsvdir; t1 starts,
	# t2 does not
	"$SWMTOOL" vm enable t2 > "$W/enable2.out" 2>&1 &&
	    "$SWMTOOL" vm disable t2 >> "$W/enable2.out" 2>&1 &&
	    [ -L /var/service/vm-t2 ] && [ -e /etc/sv/vm-t2/down ] &&
	    echo "T2LAID=yes" >> "$R"
	kill -HUP "$RSD"
	wait "$RSD"
	_i=0
	while [ "$_i" -lt 100 ] && { sv status /var/service/vm-t1 ||
	    sv status /var/service/vm-t2; } > /dev/null 2>&1; do
		sleep 0.1
		_i=$((_i + 1))
	done
	"$SWMTOOL" vm list > "$W/list7.out" 2>&1
	rm -f /run/vm/t1/serial.log
	PATH=/usr/bin:/usr/sbin:/bin:/sbin runsvdir -P /var/service \
	    >> "$W/runsvdir.log" 2>&1 &
	RSD=$!
	ready 1 && echo "READY6=yes" >> "$R"
	"$SWMTOOL" vm list > "$W/list8.out" 2>&1
	[ -e /run/vm/t2 ] || echo "T2NONE=yes" >> "$R"
	"$SWMTOOL" vm disable t1 > "$W/disable.out" 2>&1
	echo "DISABLE=$?" >> "$R"
	[ -e /etc/sv/vm-t1/down ] && echo "DOWN=yes" >> "$R"
	"$SWMTOOL" vm enable tmp > "$W/enabletmp.out" 2>&1
	echo "ENABLETMP=$?" >> "$R"
	"$SWMTOOL" vm stop t1 > "$W/stop6.out" 2>&1
	exit 0
fi

. "$(dirname "$0")/tally.sh"
PLAN=34

[ "$(id -u)" = 0 ] || skip "needs root for the namespaces"
for _p in unshare qemu-system-x86_64 runsvdir modprobe zstd cpio sha256sum \
    script ip sv setpriv; do
	command -v "$_p" > /dev/null 2>&1 || skip "no $_p"
done
[ -x "$SWMTOOL" ] || skip "no swmtool (make -C installer)"
[ -x "$B/vm_guest_init" ] || skip "vm_guest_init not built"
[ -x "$B/dhcp_serve" ] || skip "dhcp_serve not built"
[ -x "$B/vm_con_drain" ] || skip "vm_con_drain not built"
[ -r "$KERNEL" ] || skip "no $KERNEL to boot"
[ -f "/lib/modules/$KV/modules.dep" ] || skip "no /lib/modules/$KV"

W=$(mktemp -d "${TMPDIR:-/tmp}/vmboot.XXXXXX")
chmod 755 "$W"
cleanup() {
	trap : INT TERM HUP
	rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The guest's archive: its /init, its modules unpacked, their order.
G=$W/guest
mkdir -p "$G/dev" "$G/lib"
cp "$B/vm_guest_init" "$G/init"
: > "$G/modules.list"
for _m in virtio_pci virtio_console virtio_blk virtio_net button evdev; do
	modprobe -S "$KV" --show-depends "$_m" 2>/dev/null |
	    sed -n 's/^insmod \([^ ]*\).*/\1/p'
done | awk '!seen[$0]++' | while read -r _f; do
	_o="$G${_f%.zst}"
	_o="${_o%.xz}"
	_o="${_o%.gz}"
	mkdir -p "$(dirname "$_o")"
	case $_f in
	*.zst) zstd -q -d -c "$_f" > "$_o" ;;
	*.xz) xz -d -c "$_f" > "$_o" ;;
	*.gz) gzip -d -c "$_f" > "$_o" ;;
	*) cp "$_f" "$_o" ;;
	esac
	echo "${_o#"$G"}" >> "$G/modules.list"
done
[ -s "$G/modules.list" ] || skip "no modules for $KV"
(cd "$G" && find . | cpio -o -H newc --quiet) > "$W/guest.cpio" ||
    skip "no archive"

# The swmtool the services run, copied: a make here that relinks the
# tree's mid-run changes nothing.
cp "$SWMTOOL" "$W/swmtool" || skip "no copy of swmtool"

# The box's power off hook as fill writes it, its wait VM_STOP_WAIT_S's
# (vm.h): the runit leg runs it, never a copy of its numbers.
mkdir -p "$W/byol/tree" "$W/byol/root/etc/sv/swm-wl" \
    "$W/byol/root/etc/scrotwmos" "$W/byol/root/usr/lib/scrotwmos"
echo "0.0.2 2026-11-11" > "$W/byol/tree/VERSION"
printf "SWM_USER='alice'\nSWM_KEYBOARD='us'\n" > \
    "$W/byol/root/etc/sv/swm-wl/run"
printf 'modkey = Mod4\n' > "$W/byol/root/etc/scrotwmos/swm-wl.conf"
"$SWMTOOL" fill byol-update "$W/byol/tree" "$W/byol/root" \
    > "$W/byol.out" 2>&1 &&
    cp "$W/byol/root/etc/runit/shutdown.d/06-vm.sh" "$W/06-vm.sh" ||
    skip "no 06-vm.sh from fill byol-update"

timeout 600 unshare --mount --pid --net --fork --mount-proc \
    sh "$0" "$B" inner "$W"
[ -r "$W/res" ] || skip "the namespaces did not run"
. "$W/res"

# start
if [ "${START:-}" = 0 ] && grep -qx "t1: up, pid ${PID:-x}" "$W/start.out" &&
    [ "${COMM:-}" = vm-t1 ] && [ -n "${T1ID:-}" ] &&
    [ "${QUID:-}" = "$T1ID" ] && [ "$T1ID" != "$VMUID" ]; then
	pass "start: up, pid $PID qemu's (vm-t1), its own uid, not the vm user's"
else
	cat "$W/start.out" "$W/runsvdir.log"
	fail "start: ${START:-?}, comm ${COMM:-none}, uid ${QUID:-none}"
fi
if awk -v p="${PID:-x}" '$1 == "t1" && $2 == "up" && $3 == p &&
    $4 ~ /^[0-9]+s$/ { ok = 1 } END { exit !ok }' "$W/list1.out" &&
    head -1 "$W/list1.out" |
    grep -q '^name  *state  *pid  *uptime  *boot  *mac  *ip$'; then
	pass "list: t1 up, its pid, an uptime"
else
	cat "$W/list1.out"
	fail "list: t1 not up with its pid"
fi
if awk -v p="${PID:-x}" '$1 == "t1" && $2 == "up" && $3 == p { a = 1 }
    $1 == "t2" && $2 == "down" { b = 1 } END { exit !(a && b) }' \
    "$W/listnr.out"; then
	pass "list, not root: t1 up, its pid, as root's; t2 never run down"
else
	cat "$W/listnr.out"
	fail "list, not root: t1 not up with its pid, or t2 not down"
fi
# top
E=$(printf '\033')
sed "s/$E\[[0-9;?]*[A-Za-z]//g" "$W/top.out" | tr -d '\r' > "$W/top.txt"
if grep -qx \
    'name  *state  *cpu%  *rss  *read/s  *write/s  *rx/s  *tx/s  *uptime' \
    "$W/top.txt" &&
    awk '$1 == "t1" && $2 == "up" && $3 ~ /^[0-9]+(\.[0-9])?$/ &&
    $4 ~ /^[0-9.]+[BKMG]$/ && $5 ~ /^[0-9.]+[BKMG]$/ &&
    $6 ~ /^[0-9.]+[BKMG]$/ && $7 == "-" && $8 == "-" &&
    $9 ~ /^([0-9]+[dhms])+$/ { ok = 1 }
    END { exit !ok }' "$W/top.txt" &&
    grep -qx 'bad  *down  *-  *-  *-  *-  *-  *-  *- *' "$W/top.txt"; then
	pass "top: t1 up, its cpu%, rss, disk rates, no tap -, uptime; bad down, -"
else
	grep -a -E "^(name|t1|t2|bad) " "$W/top.txt" | tail -8
	fail "top: no row of t1's numbers"
fi
if [ "$(cat "$W/toprc" 2>/dev/null)" = 0 ] && [ -s "$W/tty4" ] &&
    cmp -s "$W/tty4" "$W/tty5" &&
    [ "$(grep -o "$E\[?1049[hl]" "$W/top.out" | tail -1)" = \
    "$E[?1049l" ]; then
	pass "top: q leaves, the alternate screen left, the terminal as it was"
else
	fail "top: q: exit $(cat "$W/toprc" 2>/dev/null), or the terminal changed"
fi
sed "s/$E\[[0-9;?]*[A-Za-z]//g" "$W/topnr.out" | tr -d '\r' > "$W/topnr.txt"
if awk '$1 == "t1" && $2 == "up" { ok = 1 }
    $1 == "t1" && $2 != "up" { ok = 0; exit } END { exit !ok }' \
    "$W/topnr.txt"; then
	pass "top, not root: t1 up, as root's"
else
	tail -12 "$W/topnr.txt"
	fail "top, not root: t1 not up"
fi
# ids: t1, from before them (its disk the vm user's), takes them at its
# start; t2 its own
if [ "${T1IMG:-}" = "${T1ID:-x}:${T1ID:-x}" ] && [ "${T2START:-}" = 0 ] &&
    [ -n "${T2ID:-}" ] && [ "$T2ID" != "$T1ID" ]; then
	pass "ids: t1's disk, the vm user's, its own ids' from its start; t2 its own"
else
	cat "$W/start2.out" 2>/dev/null
	fail "ids: t1's disk ${T1IMG:-?}, t1 ${T1ID:-?}, t2 ${T2ID:-?}" \
	    "(${T2START:-?})"
fi
if [ "${T1T2DISK:-}" = no ] && [ "${T1T2RUN:-}" = no ] &&
    [ "${T2T2RUN:-}" = yes ]; then
	pass "ids: t1's uid reads neither t2's disk nor its run dir; t2's its own"
else
	fail "ids: t1 reached t2's (disk ${T1T2DISK:-yes}, run" \
	    "${T1T2RUN:-yes}), or t2 not its own (${T2T2RUN:-no})"
fi
if [ "${READY1:-}" = yes ]; then
	pass "start: the guest booted (its ready line)"
else
	cat "$W/serial1.log" 2>/dev/null | tail -20
	fail "start: the guest never said ready"
fi
# console
if [ "${CON:-}" = 0 ] && grep -q "echo ping boots=1" "$W/con.out" &&
    grep -q "console t1: Ctrl-] leaves" "$W/con.err" &&
    grep -q "console t1: left" "$W/con.err"; then
	pass "console: ping there, its echo back, Ctrl-] leaves"
else
	cat "$W/con.out" "$W/con.err"
	fail "console: no line relayed (${CON:-?})"
fi
if grep -q "echo ping boots=1" "$W/con3.out" && [ -s "$W/tty0" ] &&
    cmp -s "$W/tty0" "$W/tty1"; then
	pass "console on a terminal: a line relayed, the terminal as it was"
else
	cat "$W/con3.out"
	fail "console on a terminal: no line, or the terminal left changed"
fi
if [ "${STUCK:-}" = 0 ] && grep -q "console t1: left" "$W/stuck.err"; then
	pass "console, its output taking nothing: a TERM ends it"
else
	cat "$W/stuck.err"
	fail "console, its output taking nothing: ${STUCK:-?}, not ended by TERM"
fi
if [ "${SWAP:-}" = 1 ] &&
    grep -q "/run/vm/t1/console: Permission denied" "$W/swap.err" &&
    [ "${SWAP2:-}" = 0 ] && grep -q "console t1: left" "$W/swap2.err"; then
	pass "console: a symlink swapped in for a root-only socket refused"
else
	cat "$W/swap.err" "$W/swap2.err"
	fail "console: swapped symlink ${SWAP:-?}, reachable ${SWAP2:-?}"
fi
# restart
if [ "${RESTART:-}" = 0 ] && [ -n "${PID2:-}" ] && [ "$PID2" != - ] &&
    [ "$PID2" != "$PID" ] && [ "${READY2:-}" = yes ] &&
    grep -qx "t1: powerdown" "$W/restart.out"; then
	pass "restart: powered down, up again, pid $PID2"
else
	cat "$W/restart.out"
	fail "restart: ${RESTART:-?}, pid ${PID2:-none}"
fi
# crash
if [ -n "${PID3:-}" ] && [ "$PID3" != - ] && [ "$PID3" != "$PID2" ] &&
    [ "${READY3:-}" = yes ]; then
	pass "crash: qemu killed, runit started it again, pid $PID3"
else
	fail "crash: no restart (${PID3:-none})"
fi
# stop
if [ "${STOP:-}" = 0 ] && grep -qx "t1: powerdown" "$W/stop.out" &&
    grep -qx "t1: down" "$W/stop.out" &&
    grep -q "vm_guest_init: power button" "$W/serial1.log"; then
	pass "stop: system_powerdown, the guest's power button, down"
else
	cat "$W/stop.out"
	tail -5 "$W/serial1.log" 2>/dev/null
	fail "stop: ${STOP:-?}, not powered down"
fi
if awk '$1 == "t1" && $2 == "down" && $3 == "-" { ok = 1 }
    END { exit !ok }' "$W/list2.out"; then
	pass "list: t1 down after stop"
else
	cat "$W/list2.out"
	fail "list: t1 not down after stop"
fi
if [ "$(cat "$W/disk1")" = "boots 3" ]; then
	pass "disk: three boots counted (start, restart, crash)"
else
	fail "disk: '$(cat "$W/disk1")', not boots 3"
fi
# temp
if [ "${TEMP:-}" = 0 ] && grep -q "^t1: up, temp, pid " "$W/temp.out" &&
    awk '$1 == "t1" && $2 == "temp" { ok = 1 } END { exit !ok }' \
    "$W/list3.out" && [ "${TEMPLINK:-}" = yes ] &&
    [ "${READY4:-}" = yes ]; then
	pass "temp: up as temp, its own service, booted"
else
	cat "$W/temp.out" "$W/list3.out"
	fail "temp: ${TEMP:-?}, not up as temp"
fi
if grep -q "echo ping boots=4" "$W/con2.out"; then
	pass "temp: the guest wrote its disk (boots 4) as it ran"
else
	cat "$W/con2.out"
	fail "temp: no boots 4 in the run"
fi
if [ "${STOP2:-}" = 0 ] && cmp -s "$W/sha1" "$W/sha2"; then
	pass "temp: the disk after it as before (-snapshot)"
else
	cat "$W/stop2.out"
	fail "temp: the disk changed"
fi
if [ "${TEMPGONE:-}" = yes ] && awk '$1 == "t1" && $2 == "down" { ok = 1 }
    END { exit !ok }' "$W/list4.out"; then
	pass "temp: its service gone after it stopped"
else
	cat "$W/list4.out"
	fail "temp: its service stayed"
fi
if grep -q "console t1: closed" "$W/con4.out" && [ -s "$W/tty2" ] &&
    cmp -s "$W/tty2" "$W/tty3"; then
	pass "console closed by the VM's stop: said, the terminal as it was"
else
	cat "$W/con4.out"
	fail "console closed: not said, or the terminal left changed"
fi
if [ "${DRAIN:-}" = 0 ] && grep -q "console tb: closed" "$W/drain.err"; then
	pass "console hung up, its buffer full: read to EOF, every byte out"
else
	cat "$W/drain.out" "$W/drain.err"
	fail "console hung up, its buffer full: ${DRAIN:-?}, bytes lost"
fi
# refused
if [ "${BAD:-}" = 1 ] && [ "${BADNONE:-}" = yes ] &&
    grep -q "$VD/bad.yaml:3: drive: map under it" "$W/bad.out"; then
	pass "refused: file:line said, nothing started"
else
	cat "$W/bad.out"
	fail "refused: ${BAD:-?}"
fi
# lan0
if [ "${T4START:-}" = 1 ] && [ "${T4SAID:-}" = yes ] &&
    [ "${T3TAPKEPT:-}" = yes ]; then
	pass "lan0: t4's MAC ends as t3's: its start refused, said; t3's tap kept"
else
	cat "$W/start4.out" 2>/dev/null
	fail "lan0: t4 start ${T4START:-?}, said ${T4SAID:-no}, t3's tap" \
	    "${T3TAPKEPT:-gone}"
fi
if [ "${BRIDGE:-}" = yes ] && [ "${BRSTART:-}" = 0 ] &&
    [ "${BRIF:-}" = swmq1234030 ] &&
    grep -aq "vm_guest_init: lease 10.9.0.50 on " "$W/serial3.log" &&
    grep -q "REQUEST -> ACK 10.9.0.50" "$W/serve.log"; then
	pass "lan0: t3's tap ($BRIF) in it by the run step, its lease 10.9.0.50"
else
	cat "$W/start3.out" "$W/serve.log" 2>/dev/null
	tail -10 "$W/serial3.log" 2>/dev/null
	fail "lan0: bridge ${BRIDGE:-no}, start ${BRSTART:-?}, taps '${BRIF:-}', no lease"
fi
sed "s/$E\[[0-9;?]*[A-Za-z]//g" "$W/top3.out" 2>/dev/null | tr -d '\r' \
    > "$W/top3.txt"
if awk '$1 == "t3" && $2 == "up" && $7 ~ /^[0-9.]+[BKMG]$/ &&
    $8 ~ /^[0-9.]+[BKMG]$/ { ok = 1 } END { exit !ok }' "$W/top3.txt"; then
	pass "lan0: top: t3's rx/s and tx/s, its tap's, not -"
else
	grep -a "^t3 " "$W/top3.txt" | tail -3
	fail "lan0: top: no t3 row with net rates"
fi
# lan0: qemu's words, the tap's owner and flags (IFF_PERSIST 0x0800)
_tf=$((${TAPFLAGS:-0x800} & 0x800))
if grep -q -- '-netdev tap,id=n0,fd=[0-9]' "$W/cmd3" 2>/dev/null &&
    ! grep -q 'bridge,' "$W/cmd3" && [ "${TAPOWNER:-}" = -1 ] &&
    [ "$_tf" = 0 ]; then
	pass "lan0: qemu given the tap's fd, no bridge word; the tap no user's, not persistent"
else
	cat "$W/cmd3" 2>/dev/null
	fail "lan0: owner ${TAPOWNER:-?}, flags ${TAPFLAGS:-?}"
fi
# notap
if [ -z "${NOTAP_HELD:-}" ] && [ -z "${NOTAP_NEW:-}" ] &&
    [ "${HELPERRC:-1}" != 0 ]; then
	pass "notap: nobody and the vm user get no tap, the helper no lan0"
else
	cat "$W/notap.out" "$W/helper.out" 2>/dev/null
	fail "notap: held by ${NOTAP_HELD:-none}, new by ${NOTAP_NEW:-none}, helper ${HELPERRC:-?}"
fi
# runit's TERM
if [ "${READY5:-}" = yes ] && [ "${SVSTOP:-}" = 0 ] &&
    grep -q "vm_guest_init: power button" "$W/serial5.log" &&
    grep -qx "t1: powerdown" "$W/svstop.log" &&
    grep -qx "t1: down" "$W/svstop.log" &&
    ! grep -q "terminating on signal" "$W/svstop.log" &&
    awk '$1 == "t1" && $2 == "down" { ok = 1 } END { exit !ok }' \
    "$W/list6.out"; then
	pass "runit's TERM: control/t's power button, the guest off, no TERM"
else
	cat "$W/svstop.out" "$W/svstop.log" "$W/list6.out"
	tail -5 "$W/serial5.log" 2>/dev/null
	fail "runit's TERM: ${SVSTOP:-?}, not powered down by control/t"
fi
# enable, disable
if [ "${ENABLE:-}" = 0 ] && [ "${NODOWN:-}" = yes ] &&
    grep -qx "t1: autostart on" "$W/enable.out" &&
    awk '$1 == "t1" && $2 == "down" && $5 == "on" { ok = 1 }
    END { exit !ok }' \
    "$W/list5.out"; then
	pass "enable: no down file, nothing started; list says boot on"
else
	cat "$W/enable.out" "$W/list5.out"
	fail "enable: ${ENABLE:-?}"
fi
if [ "${T2LAID:-}" = yes ] && [ "${READY6:-}" = yes ] &&
    awk '$1 == "t1" && $2 == "down" { a = 1 } $1 == "t2" && $2 == "down" { b = 1 }
    END { exit !(a && b) }' "$W/list7.out" &&
    awk '$1 == "t1" && $2 == "up" && $3 ~ /^[0-9]+$/ { a = 1 }
    $1 == "t2" && $2 == "down" && $5 == "off" { b = 1 }
    END { exit !(a && b) }' \
    "$W/list8.out" && [ "${T2NONE:-}" = yes ]; then
	pass "enable: a boot starts t1, not the disabled t2 (boot off)"
else
	cat "$W/enable2.out" "$W/list7.out" "$W/list8.out"
	fail "enable: a boot: t1 ${READY6:-not} up, t2 laid ${T2LAID:-no}, run dir ${T2NONE:-there}"
fi
if [ "${DISABLE:-}" = 0 ] && [ "${DOWN:-}" = yes ] &&
    [ "${ENABLETMP:-}" = 1 ] &&
    grep -q "tmp: temp, no autostart" "$W/enabletmp.out"; then
	pass "disable: the down file; a temp VM's enable refused"
else
	cat "$W/disable.out" "$W/enabletmp.out"
	fail "disable: ${DISABLE:-?}, enable tmp ${ENABLETMP:-?}"
fi
tally_done
