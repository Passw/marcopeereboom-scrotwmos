#!/bin/sh
# Kernel truth tests: the signed guest-std blob verifies, boots and
# says hello, tampering and unknown flavors are refused; then swm-vmm
# end to end — bus wire, halt, deadline, pixel window, disk, the -k
# path on the blob itself — and the host's own kernel direct-loaded
# with mkguestrd's initramfs.  qemu stands in only where swm-vmm
# cannot run.
#
# usage: sh test_kernel.sh [blobdir]

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/build/kernel}"
VERIFY="$ROOT/scripts/kernel-verify.sh"

. "$(cd "$(dirname "$0")" && pwd)/tally.sh"

# Poll a log for a pattern, up to $3 tenths of a second.
wait_log() {
	_n=0
	while [ $_n -lt "$3" ]; do
		grep -q "$1" "$2" 2>/dev/null && return 0
		sleep 0.1
		_n=$((_n + 1))
	done
	return 1
}

ARCH="$(uname -m)"
case "$ARCH" in
aarch64)
	QEMU="$(command -v qemu-system-aarch64 2>/dev/null || true)"
	;;
x86_64)
	QEMU="$(command -v qemu-system-x86_64 2>/dev/null || true)"
	[ -n "$QEMU" ] || [ ! -x /usr/libexec/qemu-kvm ] || \
	    QEMU=/usr/libexec/qemu-kvm
	;;
*)
	skip "unsupported arch: $ARCH"
	;;
esac
[ -f "$OUT/index" ] || skip "no kernel artifacts (build with: make kernel)"

# The blob bakes the agent into its initramfs: a blob older than the
# kernel sources is a different program wearing this tree's name, and
# running it produces misleading FAILs, not honest ones.  Branch
# switches refresh source mtimes, so after a checkout this demands a
# rebuild even when content matches — that is the cheap side of the
# trade.
for _src in "$ROOT/kernel"/* "$ROOT/kernel/keys"/* \
    "$ROOT/scripts/mkkernel.sh"; do
	[ -f "$_src" ] || continue
	if [ "$_src" -nt "$OUT/index" ]; then
		skip "kernel artifacts older than $_src (rebuild: make kernel)"
	fi
done

# qemu is the oracle only where our own loader cannot run: the TCG
# boot smoke everywhere, the wire over qemu on a box with no KVM or no
# backend.  Neither gates the rest.
WIRETEST="$ROOT/build/regress/vm_wire_test"
VMM="$ROOT/build/vmm/swm-vmm"
HALTTEST="$ROOT/build/regress/test_vmm_halt"
HOSTK_ANY="/nonexistent/bzImage"	# refused before it is ever opened
VMM_OK=0
[ -e /dev/kvm ] && [ -x "$VMM" ] && VMM_OK=1
# Five artifact asserts and thirty over swm-vmm; the qemu wire leg
# (three) only stands in where swm-vmm cannot run.
PLAN=$((35 + (1 - VMM_OK) * 3))
[ -n "$QEMU" ] || skip_note "no qemu system emulator for $ARCH" 1

# Boot the blob; arch decides machine, console, and accelerator.
# stdin comes from /dev/null: -nographic qemu muxes its monitor on
# stdio and takes the terminal raw — run foreground from an
# interactive shell it hangs producing ZERO output until the
# timeout.
run_qemu() {
	_blob="$1"
	_log="$2"
	shift 2
	case "$ARCH" in
	aarch64)
		timeout 240 "$QEMU" -M virt -cpu max -m 512 \
		    -nographic -no-reboot -kernel "$_blob" "$@" \
		    < /dev/null > "$_log" 2>&1
		;;
	x86_64)
		timeout 240 "$QEMU" -M q35 -cpu max -m 512 \
		    -nographic -no-reboot -kernel "$_blob" \
		    -append "console=ttyS0" "$@" \
		    < /dev/null > "$_log" 2>&1
		;;
	esac
}

WORK=$(mktemp -d /tmp/swmkrn.XXXXXX)
QPID=""
VPID=""
# Only pids this script started, and the work dir.
cleanup() {
	[ -n "$QPID" ] && kill "$QPID" 2>/dev/null
	[ -n "$VPID" ] && kill "$VPID" 2>/dev/null
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM HUP

echo "=== kernel artifact tests ==="

# ── unit: index round-trip ──────────────────────────────────────────
LINE=$(grep '^guest-std ' "$OUT/index" | head -1 || true)
set -- $LINE
if [ $# -eq 4 ] && [ "${#3}" -eq 64 ] && [ -f "$OUT/$4" ]; then
	pass "index entry round-trips (guest-std $2)"
	BLOB="$4"
else
	fail "index entry malformed: '$LINE'"
	tally_done
fi

# ── positive: signature chain verifies ──────────────────────────────
if sh "$VERIFY" guest-std "$OUT" >/dev/null 2>&1; then
	pass "trust chain verifies"
else
	fail "trust chain does not verify"
fi

# ── positive: the blob boots and says hello ─────────────────────────
if [ -n "$QEMU" ]; then
	run_qemu "$OUT/$BLOB" "$WORK/serial.log" || true
	if grep -q 'guest-std hello' "$WORK/serial.log"; then
		pass "guest-std boots: hello on serial"
	else
		tail -10 "$WORK/serial.log" | sed 's/^/    /'
		fail "no hello from guest (TCG boot)"
	fi
fi

# ── negative: bit-flipped blob is refused ───────────────────────────
mkdir -p "$WORK/tampered"
cp "$OUT/index" "$OUT/index.sig" "$WORK/tampered/"
cp "$OUT/$BLOB" "$WORK/tampered/$BLOB"
printf 'X' | dd of="$WORK/tampered/$BLOB" bs=1 seek=4096 conv=notrunc 2>/dev/null
if sh "$VERIFY" guest-std "$WORK/tampered" >/dev/null 2>&1; then
	fail "tampered blob VERIFIED (trust chain broken)"
else
	pass "tampered blob refused"
fi

# ── negative: flavor missing from index is refused ──────────────────
if sh "$VERIFY" guest-nonexistent "$OUT" >/dev/null 2>&1; then
	fail "unknown flavor VERIFIED"
else
	pass "flavor missing from index refused"
fi

# ── bus wire over virtio-console ────────────────────────────────────
#
# The guest agent (in the initramfs) serves the bus on /dev/hvc0;
# the host end is libbus verbatim against qemu's chardev socket.
# The wire asserts live in the swm-vmm section; this is
# the oracle where swm-vmm cannot run.

if [ "$VMM_OK" -eq 1 ]; then
	echo "  note: wire asserts run over swm-vmm on this box; qemu leg not applicable"
elif [ ! -x "$WIRETEST" ]; then
	skip_note "vm_wire_test not built (make check-kernel builds it)" 3
elif [ -z "$QEMU" ]; then
	skip_note "wire over qemu: no qemu" 3
else
	QPID=""
	run_qemu "$OUT/$BLOB" "$WORK/wire-serial.log" \
	    -device virtio-serial-pci \
	    -chardev socket,id=c0,path="$WORK/wire.sock",server=on,wait=off \
	    -device virtserialport,chardev=c0 &
	QPID=$!

	# Attach the peer BEFORE the guest boots, as the compositor
	# does: qemu 11 tears the listener down when the guest opens a
	# port nobody is attached to, and an established connection is
	# also the production shape.  The handshake blocks until the
	# agent opens the port; PORT_OPEN gates delivery on both
	# transports.
	_i=0
	while [ $_i -lt 100 ]; do
		[ -S "$WORK/wire.sock" ] && break
		sleep 0.1
		_i=$((_i + 1))
	done
	timeout 120 "$WIRETEST" "$WORK/wire.sock" \
	    > "$WORK/wire.out" 2>&1 &
	WTPID=$!

	if wait_log 'guest-std wire ready' "$WORK/wire-serial.log" 2400; then
		pass "wire: guest found the port and listens"
	else
		fail "guest never reported wire ready"
	fi

	if wait "$WTPID"; then
		pass "wire: handshake + PONG over virtio-console"
	else
		sed 's/^/    /' "$WORK/wire.out" 2>/dev/null
		tail -5 "$WORK/wire-serial.log" | sed 's/^/    /'
		fail "wire echo failed"
	fi

	if wait_log 'guest-std wire ok' "$WORK/wire-serial.log" 50; then
		pass "wire: guest reports handshake on serial"
	else
		fail "guest never reported wire ok"
	fi

	kill "$QPID" 2>/dev/null
	wait "$QPID" 2>/dev/null
	QPID=""
fi

# ── our own loader (KVM) ────────────────────────────────────────────

if [ "$VMM_OK" -ne 1 ]; then
	skip_note "swm-vmm (needs /dev/kvm and make vmm)" 30
else
	# No wire: the agent says hello and powers off, and the power-off
	# is the guest writing SLP_EN to the sleep port our FADT names,
	# which the VMM takes as a clean end.
	if timeout 60 "$VMM" -d "$OUT" -t 20 > "$WORK/vmm.log" 2>&1 && \
	    grep -q 'guest-std hello' "$WORK/vmm.log" && \
	    grep -q 'guest powered off' "$WORK/vmm.log"; then
		pass "swm-vmm boots the signed blob to hello; the guest powers off through ACPI"
	else
		tail -8 "$WORK/vmm.log" | sed 's/^/    /'
		fail "swm-vmm boot failed, or the guest could not power off"
	fi
	# A kernel that finds its tables or its CPUID at odds with itself
	# says "Firmware Bug"; ours must give it no cause.
	if grep -q 'Firmware Bug' "$WORK/vmm.log"; then
		grep 'Firmware Bug' "$WORK/vmm.log" | sed 's/^/    /'
		fail "the guest kernel reports a firmware bug: our tables or CPUID lie"
	else
		pass "swm-vmm boot: the guest kernel reports no firmware bug"
	fi

	if timeout 60 "$VMM" -d "$WORK/tampered" -t 20 \
	    > "$WORK/vmm-tamper.log" 2>&1; then
		fail "swm-vmm BOOTED a tampered blob"
	else
		pass "swm-vmm refuses the tampered blob"
	fi

	# ── a VM is a session ──────────────────────────────────────────
	#
	# Same agent, same libbus bytes; the transport is our virtio-mmio
	# device, and the VMM is launched the way every
	# session daemon is: vm_wire_test -s runs the none driver —
	# socketpair, fork, exec swm-vmm -f <fd> — then speaks the bus,
	# sends SHUTDOWN, destroys, and expects EOF.  The VMM's serial
	# console lands in the same log.

	# Negative: the bus must be a socket; a stray fd number is refused
	# before the guest runs.
	if timeout 60 "$VMM" -d "$OUT" -t 5 -f 99 \
	    > "$WORK/vmm-badfd.log" 2>&1; then
		fail "swm-vmm accepted a closed fd as its bus"
	elif grep -q 'not a socket' "$WORK/vmm-badfd.log" && \
	    grep -q 'wire setup failed' "$WORK/vmm-badfd.log"; then
		pass "swm-vmm refuses a bus fd that is not a socket"
	else
		tail -3 "$WORK/vmm-badfd.log" | sed 's/^/    /'
		fail "swm-vmm failed the bad bus fd for the wrong reason"
	fi

	# The halt reaches a guest that never exits: hostile is exit 2.
	# timeout: a lost kick must FAIL here, not hang the harness.
	if [ -x "$HALTTEST" ]; then
		if timeout 60 "$HALTTEST" > "$WORK/halt.out" 2>&1; then
			pass "swm-vmm halts a spinning guest: hostile 2, peer 0, deadline 0"
		else
			sed 's/^/    /' "$WORK/halt.out"
			fail "swm-vmm halt did not reach a spinning guest"
		fi
	else
		skip_note "test_vmm_halt not built" 1
	fi

	# The -t deadline fires on its own.
	timeout 60 "$VMM" -d "$OUT" -t 1 > "$WORK/vmm-alarm.log" 2>&1
	RC=$?
	if [ "$RC" -eq 0 ] && \
	    grep -q 'signal 14, stopping guest' "$WORK/vmm-alarm.log"; then
		pass "swm-vmm stops clean on its deadline"
	else
		echo "    exit=$RC"
		tail -3 "$WORK/vmm-alarm.log" | sed 's/^/    /'
		fail "swm-vmm did not stop cleanly on its deadline"
	fi

	# TERM ends a guest nobody is talking to, cleanly.
	"$VMM" -d "$OUT" -t 400 > "$WORK/vmm-term.log" 2>&1 &
	VPID=$!
	wait_log 'guest-std hello' "$WORK/vmm-term.log" 300
	kill -TERM "$VPID" 2>/dev/null
	# Bounded: a TERM that does not land is the regression this leg
	# exists to catch — it must FAIL, not hang the harness on wait.
	_i=0
	while [ $_i -lt 300 ]; do
		kill -0 "$VPID" 2>/dev/null || break
		sleep 0.1
		_i=$((_i + 1))
	done
	if kill -0 "$VPID" 2>/dev/null; then
		kill -9 "$VPID" 2>/dev/null
		wait "$VPID" 2>/dev/null
		RC=137
	else
		wait "$VPID"
		RC=$?
	fi
	VPID=""
	if [ "$RC" -eq 0 ] && \
	    grep -q 'signal 15, stopping guest' "$WORK/vmm-term.log"; then
		pass "swm-vmm stops clean on TERM"
	else
		echo "    exit=$RC"
		tail -3 "$WORK/vmm-term.log" | sed 's/^/    /'
		fail "swm-vmm did not stop cleanly on TERM"
	fi

	FBTEST="$ROOT/build/regress/test_vmm_fb"
	if [ ! -x "$FBTEST" ]; then
		skip_note "test_vmm_fb not built" 1
	elif "$FBTEST" "$VMM" "$OUT" > "$WORK/fb.log" 2>&1; then
		pass "the pixel window reaches the compositor read-only"
	else
		sed 's/^/    /' "$WORK/fb.log" | tail -8
		fail "the pixel window did not reach the compositor"
	fi

	# The guest's serial rides the VMM's stdout.  A log reader that
	# went away must not let the guest's next byte end the VMM by
	# SIGPIPE, with none of the exit codes: the deadline must still
	# be what ends it, and the exit still 0.
	( timeout 60 "$VMM" -d "$OUT" -t 5 < /dev/null 2> "$WORK/vmm-pipe.err"
	  echo "vmm exit=$?" > "$WORK/vmm-pipe.rc" ) | head -c 1 > /dev/null
	if grep -q '^vmm exit=0$' "$WORK/vmm-pipe.rc" 2>/dev/null && \
	    grep -q 'signal 14, stopping guest' "$WORK/vmm-pipe.err"; then
		pass "swm-vmm outlives a serial reader that went away"
	else
		cat "$WORK/vmm-pipe.rc" 2>/dev/null | sed 's/^/    /'
		tail -3 "$WORK/vmm-pipe.err" | sed 's/^/    /'
		fail "swm-vmm did not survive the serial pipe closing"
	fi

	# ── the disk ───────────────────────────────────────────────────
	#
	# A -b that is not a regular read-write file is refused before
	# the guest exists.  A real one is /dev/vda inside, XFS from the
	# host's mkfs, and the guest bumps a number on it every boot: the
	# second boot reading what the first wrote is the reboot proof.
	# No wire, so the guest says its piece and powers off.
	if timeout 60 "$VMM" -d "$OUT" -t 5 -b 0 < /dev/null \
	    > "$WORK/vmm-baddisk.log" 2>&1; then
		fail "swm-vmm accepted /dev/null as a disk"
	elif grep -q 'not a regular file' "$WORK/vmm-baddisk.log" && \
	    grep -q 'disk setup failed' "$WORK/vmm-baddisk.log"; then
		pass "swm-vmm refuses a disk that is not a regular file"
	else
		tail -3 "$WORK/vmm-baddisk.log" | sed 's/^/    /'
		fail "swm-vmm failed the bad disk for the wrong reason"
	fi

	# One kernel per boot: -k excludes the blob's -d and -F, and -i
	# means nothing without -k, since the blob carries its initramfs.
	if timeout 30 "$VMM" -k "$HOSTK_ANY" -d "$OUT" -t 1 < /dev/null \
	    > "$WORK/vmm-kd.log" 2>&1; then
		fail "swm-vmm accepted -k together with -d"
	elif grep -q 'takes no -d or -F' "$WORK/vmm-kd.log"; then
		pass "swm-vmm refuses -k together with -d"
	else
		tail -2 "$WORK/vmm-kd.log" | sed 's/^/    /'
		fail "swm-vmm refused -k with -d for the wrong reason"
	fi
	if timeout 30 "$VMM" -d "$OUT" -i /dev/null -t 1 < /dev/null \
	    > "$WORK/vmm-i.log" 2>&1; then
		fail "swm-vmm accepted -i without -k"
	elif grep -q 'needs -k' "$WORK/vmm-i.log"; then
		pass "swm-vmm refuses -i without -k"
	else
		tail -2 "$WORK/vmm-i.log" | sed 's/^/    /'
		fail "swm-vmm refused -i without -k for the wrong reason"
	fi

	# The blob is itself a bzImage: -k boots it as a file, no chain
	# checked and the log says so, and it powers off through ACPI —
	# the -k path proven without a host kernel.  An initrd the size
	# of RAM, an empty kernel file and a truncated one are refused
	# before a vcpu exists, and -k never takes the blob's -F.
	if timeout 60 "$VMM" -k "$OUT/$BLOB" -t 20 < /dev/null \
	    > "$WORK/vmm-kblob.log" 2>&1 && \
	    grep -q 'booting .* (as it is)' "$WORK/vmm-kblob.log" && \
	    grep -q 'guest-std hello' "$WORK/vmm-kblob.log" && \
	    grep -q 'guest powered off' "$WORK/vmm-kblob.log"; then
		pass "swm-vmm -k boots the blob as a file, unverified and said so"
	else
		tail -6 "$WORK/vmm-kblob.log" | sed 's/^/    /'
		fail "swm-vmm -k did not boot the blob as a file"
	fi
	truncate -s 512M "$WORK/hole.img"
	if timeout 30 "$VMM" -k "$OUT/$BLOB" -i "$WORK/hole.img" -t 1 \
	    < /dev/null > "$WORK/vmm-kbig.log" 2>&1; then
		fail "swm-vmm accepted an initrd the size of the guest's RAM"
	elif grep -q 'initrd does not fit' "$WORK/vmm-kbig.log"; then
		pass "swm-vmm refuses an initrd that cannot sit above the kernel"
	else
		tail -3 "$WORK/vmm-kbig.log" | sed 's/^/    /'
		fail "the oversize initrd was refused for the wrong reason"
	fi
	rm -f "$WORK/hole.img"
	if timeout 30 "$VMM" -k /dev/null -t 1 < /dev/null \
	    > "$WORK/vmm-knull.log" 2>&1; then
		fail "swm-vmm accepted an empty kernel file"
	elif grep -q 'kernel load failed' "$WORK/vmm-knull.log"; then
		pass "swm-vmm refuses an empty kernel file"
	else
		tail -3 "$WORK/vmm-knull.log" | sed 's/^/    /'
		fail "the empty kernel was refused for the wrong reason"
	fi
	head -c 2M "$OUT/$BLOB" > "$WORK/truncated.img"
	if timeout 30 "$VMM" -k "$WORK/truncated.img" -t 5 < /dev/null \
	    > "$WORK/vmm-ktrunc.log" 2>&1; then
		fail "swm-vmm booted a truncated kernel"
	elif grep -q 'payload shorter than its header says' \
	    "$WORK/vmm-ktrunc.log"; then
		pass "swm-vmm refuses a truncated kernel by its own header"
	else
		tail -3 "$WORK/vmm-ktrunc.log" | sed 's/^/    /'
		fail "the truncated kernel was refused for the wrong reason, or not"
	fi
	rm -f "$WORK/truncated.img"
	if timeout 30 "$VMM" -k "$OUT/$BLOB" -F guest-std -t 1 < /dev/null \
	    > "$WORK/vmm-kF.log" 2>&1; then
		fail "swm-vmm accepted -k together with -F"
	elif grep -q 'takes no -d or -F' "$WORK/vmm-kF.log"; then
		pass "swm-vmm refuses -k together with -F"
	else
		tail -2 "$WORK/vmm-kF.log" | sed 's/^/    /'
		fail "swm-vmm refused -k with -F for the wrong reason"
	fi

	# ── the host's own kernel ────────────────────────────────────────
	#
	# Not our blob: the kernel the host runs, as it is on /boot, with
	# the initramfs mkguestrd builds from our agent and the host's
	# modules.  It finds the serial port and our devices through the
	# ACPI tables, inserts the modules, mounts the disk, and counts —
	# the same proof as the blob's, on the kernel a real VM boots.
	# Needs the kernel readable, its modules, modprobe, mkfs.xfs, and
	# zstd where the modules are packed with it.
	HOSTK="/boot/vmlinuz-$(uname -r)"
	HOSTMODS="/lib/modules/$(uname -r)"
	_tools=1
	for _t in mkfs.xfs modprobe; do
		command -v "$_t" > /dev/null 2>&1 || _tools=0
	done
	if [ -d "$HOSTMODS" ] && \
	    [ -n "$(find "$HOSTMODS" -name '*.ko.zst' -print -quit 2>/dev/null)" ] && \
	    ! command -v zstd > /dev/null 2>&1; then
		_tools=0
	fi
	if [ ! -r "$HOSTK" ] || [ ! -d "$HOSTMODS" ] || [ "$_tools" -ne 1 ]; then
		skip_note "host kernel $HOSTK, its modules, mkfs.xfs, modprobe or zstd missing" 4
	elif ! sh "$ROOT/scripts/mkguestrd.sh" "$(uname -r)" "$OUT/init" \
	    "$WORK/guest.cpio" > "$WORK/mkguestrd.log" 2>&1; then
		sed 's/^/    /' "$WORK/mkguestrd.log" | tail -5
		fail "mkguestrd could not build the host kernel's initramfs"
		fail "host kernel: the agent boots: not reached"
		fail "host kernel: the modules load: not reached"
		fail "host kernel: the disk counts: not reached"
	else
		# What the builder resolved, from its own word; the agent's
		# count must match it, and the kernel's own lines must show
		# the disk the modules brought.
		_want=$(sed -n 's/^mkguestrd: .* modules://p' "$WORK/mkguestrd.log" | \
		    wc -w | tr -d ' ')
		truncate -s 512M "$WORK/hostdisk.img"
		mkfs.xfs -q "$WORK/hostdisk.img" > "$WORK/mkfs-host.log" 2>&1 || \
		    sed 's/^/    /' "$WORK/mkfs-host.log"
		for _n in 1 2; do
			timeout 60 "$VMM" -k "$HOSTK" -i "$WORK/guest.cpio" -t 15 \
			    -b 9 9<> "$WORK/hostdisk.img" < /dev/null \
			    > "$WORK/vmm-host$_n.log" 2>&1
			tr -d '\r' < "$WORK/vmm-host$_n.log" > "$WORK/vmm-host$_n.txt"
		done
		if grep -q '^guest-std hello$' "$WORK/vmm-host1.txt" && \
		    grep -q 'ACPI: DSDT.*SWMVMM' "$WORK/vmm-host1.txt" && \
		    grep 'Kernel command line:' "$WORK/vmm-host1.txt" | \
		    grep -qv 'virtio_mmio.device=' && \
		    grep -q 'guest powered off' "$WORK/vmm-host1.txt"; then
			pass "host kernel: $(basename "$HOSTK") reads our tables, no device token, boots our agent, powers off"
		else
			grep -E 'guest-std|swm-vmm|panic|DSDT|command line' \
			    "$WORK/vmm-host1.txt" | tail -8 | sed 's/^/    /'
			fail "host kernel: the agent never said hello, or the tables were not read"
		fi
		if grep -q "^guest-std modules $_want loaded for $(uname -r)\$" \
		    "$WORK/vmm-host1.txt" && \
		    ! grep -q 'guest-std kernel skew' "$WORK/vmm-host1.txt"; then
			pass "host kernel: the agent inserted all $_want modules for the kernel it runs"
		else
			grep -E 'guest-std|module' "$WORK/vmm-host1.txt" | tail -8 | \
			    sed 's/^/    /'
			fail "host kernel: not every module loaded, or a skew was reported"
		fi
		for _n in 1 2; do
			if grep -q "^guest-std disk boot $_n\$" "$WORK/vmm-host$_n.txt" && \
			    grep -q 'virtio_blk virtio[0-9]*: \[vda\]' "$WORK/vmm-host$_n.txt" && \
			    grep -q 'XFS (vda): Ending clean mount' "$WORK/vmm-host$_n.txt"; then
				pass "host kernel boot $_n: vda by the host's virtio_blk, XFS mounted, counted $_n"
			else
				grep -E 'guest-std|vda|XFS' "$WORK/vmm-host$_n.txt" | \
				    tail -8 | sed 's/^/    /'
				fail "host kernel boot $_n: no disk count, or not by the modules"
			fi
		done
	fi

	if ! command -v mkfs.xfs > /dev/null 2>&1; then
		skip_note "mkfs.xfs not installed; the disk boots need a filesystem" 2
	else
		# Sparse: mkfs.xfs wants 300M and the guest touches a page.
		truncate -s 512M "$WORK/disk.img"
		mkfs.xfs -q "$WORK/disk.img" > "$WORK/mkfs.log" 2>&1 || \
		    sed 's/^/    /' "$WORK/mkfs.log"
		# No wire: the guest counts, scans 5s for a vport, and
		# powers itself off through ACPI, which ends the VMM; the
		# deadline is the backstop.
		for _n in 1 2; do
			timeout 60 "$VMM" -d "$OUT" -t 15 -b 9 9<> "$WORK/disk.img" \
			    < /dev/null > "$WORK/vmm-disk$_n.log" 2>&1
			# The guest's console is a tty: its lines end CR LF.
			if tr -d '\r' < "$WORK/vmm-disk$_n.log" | \
			    grep -q "^guest-std disk boot $_n\$"; then
				pass "boot $_n: the guest mounted /dev/vda and counted $_n"
			else
				grep -E 'guest-std|virtio|vda|XFS|xfs' "$WORK/vmm-disk$_n.log" | \
				    tail -8 | sed 's/^/    /'
				fail "boot $_n: no disk count from the guest"
			fi
		done
	fi

	if [ ! -x "$WIRETEST" ]; then
		skip_note "vm_wire_test not built (make check-kernel builds it)" 7
	else
		# The session: launched, spoken to, shut down, destroyed.
		if timeout 300 "$WIRETEST" -s > "$WORK/vmm-wire.log" 2>&1; then
			pass "swm-vmm session: launched through the none driver, handshake + PONG"
		else
			tail -8 "$WORK/vmm-wire.log" | sed 's/^/    /'
			fail "swm-vmm session failed"
		fi
		# The tables are the only way the guest can have found its
		# wire: the DSDT was read, and its command line carries no
		# device token.
		if grep -q 'ACPI: DSDT.*SWMVMM' "$WORK/vmm-wire.log" && \
		    grep 'Kernel command line:' "$WORK/vmm-wire.log" | \
		    grep -qv 'virtio_mmio.device='; then
			pass "swm-vmm session: the guest read our ACPI tables, no device token on its command line"
		else
			grep -E 'DSDT|command line' "$WORK/vmm-wire.log" | sed 's/^/    /'
			fail "the guest never saw our DSDT, or a device token is back"
		fi
		if grep -q 'guest-std wire ok' "$WORK/vmm-wire.log"; then
			pass "swm-vmm session: guest reports handshake on serial"
		else
			fail "swm-vmm guest never reported wire ok"
		fi
		if grep -q 'guest-std shutdown' "$WORK/vmm-wire.log"; then
			pass "swm-vmm session: SHUTDOWN over the bus powers the guest off"
		else
			fail "guest did not act on SHUTDOWN"
		fi
		# SHUTDOWN ends the guest by its own hand: it powers off
		# through ACPI, the VMM exits, destroy finds it gone within
		# the grace and never needs the TERM.
		if grep -q 'WIRE DESTROY-OK' "$WORK/vmm-wire.log" && \
		    grep -q 'guest powered off' "$WORK/vmm-wire.log" && \
		    grep -q 'WIRE EOF-OK' "$WORK/vmm-wire.log"; then
			pass "swm-vmm session: SHUTDOWN powers the guest off, destroy finds it gone, the bus reads EOF"
		else
			grep -E 'WIRE|stopping|powered' "$WORK/vmm-wire.log" | sed 's/^/    /'
			fail "SHUTDOWN did not end the session by the guest's own power-off"
		fi

		# TERM inside the SHUTDOWN grace: grace=0 lands the TERM
		# while the agent is still reading the SHUTDOWN, and the
		# signal must win cleanly — destroy, EOF, no wedge.
		if SWM_SHUTDOWN_GRACE_MS=0 timeout 300 "$WIRETEST" -s \
		    > "$WORK/vmm-graze.log" 2>&1 && \
		    grep -q 'WIRE DESTROY-OK' "$WORK/vmm-graze.log" && \
		    grep -q 'WIRE EOF-OK' "$WORK/vmm-graze.log"; then
			pass "swm-vmm session: TERM during the SHUTDOWN grace stays clean"
		else
			tail -6 "$WORK/vmm-graze.log" | sed 's/^/    /'
			fail "TERM during the SHUTDOWN grace broke the contract"
		fi

		# Death is contained: kill -9 the VMM, the bus reads EOF.
		# The driver then destroys the already-reaped pid: fast,
		# ESRCH/ECHILD-tolerant, no recycled-pid SIGKILL.
		if timeout 300 "$WIRETEST" -s -k > "$WORK/vmm-kill.log" 2>&1 && \
		    grep -q 'WIRE EOF-OK after kill' "$WORK/vmm-kill.log" && \
		    grep -q 'WIRE REAPED-OK' "$WORK/vmm-kill.log" && \
		    grep -q 'WIRE DESTROY-REAPED-OK' "$WORK/vmm-kill.log"; then
			pass "swm-vmm session: kill -9 reaches the bus as EOF, reaped"
		else
			tail -6 "$WORK/vmm-kill.log" | sed 's/^/    /'
			fail "a killed VMM did not surface as EOF"
		fi
	fi
fi

tally_done
