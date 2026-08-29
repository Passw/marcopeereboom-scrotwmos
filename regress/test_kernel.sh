#!/bin/sh
# Kernel artifact truth tests: the signed guest-std Image boots and
# says hello; tampering and unknown flavors are refused.
#
# usage: sh test_kernel.sh [blobdir]

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/build/kernel}"
VERIFY="$ROOT/scripts/kernel-verify.sh"

PASS=0
FAIL=0
TOTAL=0

pass() { PASS=$((PASS + 1)); TOTAL=$((TOTAL + 1)); printf "  PASS: %s\n" "$1"; }
fail() { FAIL=$((FAIL + 1)); TOTAL=$((TOTAL + 1)); printf "  FAIL: %s\n" "$1"; }
skip() { echo "SKIP: $1"; exit 0; }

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

# qemu is the oracle only where our own loader cannot run: the TCG
# boot smoke everywhere, the wire over qemu on a box with no KVM or no
# backend.  Neither gates the rest.
WIRETEST="$ROOT/build/regress/vm_wire_test"
VMM="$ROOT/build/vmm/swm-vmm"
HALTTEST="$ROOT/build/regress/test_vmm_halt"
VMM_OK=0
[ -e /dev/kvm ] && [ -x "$VMM" ] && VMM_OK=1
[ -n "$QEMU" ] || echo "  SKIP: no qemu system emulator for $ARCH"

# Boot the blob; arch decides machine, console, and accelerator.
run_qemu() {
	_blob="$1"
	_log="$2"
	shift 2
	case "$ARCH" in
	aarch64)
		timeout 240 "$QEMU" -M virt -cpu max -m 512 \
		    -nographic -no-reboot -kernel "$_blob" "$@" \
		    > "$_log" 2>&1
		;;
	x86_64)
		timeout 240 "$QEMU" -M q35 -cpu max -m 512 \
		    -nographic -no-reboot -kernel "$_blob" \
		    -append "console=ttyS0" "$@" > "$_log" 2>&1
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
trap cleanup EXIT INT TERM

echo "=== kernel artifact tests ==="

# ── unit: index round-trip ──────────────────────────────────────────
LINE=$(grep '^guest-std ' "$OUT/index" | head -1 || true)
set -- $LINE
if [ $# -eq 4 ] && [ "${#3}" -eq 64 ] && [ -f "$OUT/$4" ]; then
	pass "index entry round-trips (guest-std $2)"
	BLOB="$4"
else
	fail "index entry malformed: '$LINE'"
	echo "--- $PASS/$TOTAL passed ---"
	exit 1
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

if [ ! -x "$WIRETEST" ]; then
	echo "  SKIP: vm_wire_test not built (make check-kernel builds it)"
elif [ "$VMM_OK" -eq 1 ]; then
	echo "  SKIP: wire over qemu: the wire asserts run over swm-vmm here"
elif [ -z "$QEMU" ]; then
	echo "  SKIP: wire over qemu: no qemu"
else
	QPID=""
	run_qemu "$OUT/$BLOB" "$WORK/wire-serial.log" \
	    -device virtio-serial-pci \
	    -chardev socket,id=c0,path="$WORK/wire.sock",server=on,wait=off \
	    -device virtconsole,chardev=c0 &
	QPID=$!

	# Wait for the agent to reach raw mode; bytes sent to the
	# cooked tty before that would be echoed and mangled.
	wait_log 'guest-std wire ready' "$WORK/wire-serial.log" 300

	if [ -S "$WORK/wire.sock" ] && \
	    timeout 120 "$WIRETEST" "$WORK/wire.sock" \
	    > "$WORK/wire.out" 2>&1; then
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
	echo "  SKIP: swm-vmm (needs /dev/kvm and make vmm)"
else
	if timeout 60 "$VMM" -d "$OUT" -t 20 > "$WORK/vmm.log" 2>&1 && \
	    grep -q 'guest-std hello' "$WORK/vmm.log"; then
		pass "swm-vmm boots the signed blob to hello"
	else
		tail -8 "$WORK/vmm.log" | sed 's/^/    /'
		fail "swm-vmm boot failed"
	fi

	if timeout 60 "$VMM" -d "$WORK/tampered" -t 20 \
	    > "$WORK/vmm-tamper.log" 2>&1; then
		fail "swm-vmm BOOTED a tampered blob"
	else
		pass "swm-vmm refuses the tampered blob"
	fi

	# ── the wire over swm-vmm's own virtio-console ──────────────
	#
	# Same agent, same libbus bytes; the transport is now our
	# virtio-mmio device and the socket is swm-vmm's, not qemu's.
	# One peer per session: its hang-up ends the guest.

	# Negative: a socket path that cannot fit sun_path, one in a
	# directory that does not exist, and one that is a regular file.
	# All refused before the guest runs, each for the right reason,
	# and the file is left alone.
	LONG=$(printf 'x%.0s' $(seq 1 110))
	if timeout 60 "$VMM" -d "$OUT" -t 5 -w "$WORK/$LONG" \
	    > "$WORK/vmm-long.log" 2>&1; then
		fail "swm-vmm accepted an over-long socket path"
	elif grep -q 'too long' "$WORK/vmm-long.log"; then
		pass "swm-vmm refuses an over-long socket path"
	else
		tail -3 "$WORK/vmm-long.log" | sed 's/^/    /'
		fail "swm-vmm failed the long path for the wrong reason"
	fi
	if timeout 60 "$VMM" -d "$OUT" -t 5 -w "$WORK/nodir/wire.sock" \
	    > "$WORK/vmm-nodir.log" 2>&1; then
		fail "swm-vmm accepted an unbindable socket path"
	elif grep -q 'wire setup failed' "$WORK/vmm-nodir.log"; then
		pass "swm-vmm refuses an unbindable socket path"
	else
		tail -3 "$WORK/vmm-nodir.log" | sed 's/^/    /'
		fail "swm-vmm failed the bad directory for the wrong reason"
	fi
	: > "$WORK/vmm-file.sock"
	if timeout 60 "$VMM" -d "$OUT" -t 5 -w "$WORK/vmm-file.sock" \
	    > "$WORK/vmm-file.log" 2>&1; then
		fail "swm-vmm accepted a regular file as its socket path"
	elif grep -q 'wire setup failed' "$WORK/vmm-file.log" && \
	    [ -f "$WORK/vmm-file.sock" ]; then
		pass "swm-vmm refuses a regular file at the socket path, keeps it"
	else
		tail -3 "$WORK/vmm-file.log" | sed 's/^/    /'
		fail "swm-vmm mishandled a regular file at the socket path"
	fi

	# The halt reaches a guest that never exits: hostile is exit 2.
	if [ -x "$HALTTEST" ]; then
		if "$HALTTEST" > "$WORK/halt.out" 2>&1; then
			pass "swm-vmm halts a spinning guest: hostile 2, peer 0, deadline 0"
		else
			sed 's/^/    /' "$WORK/halt.out"
			fail "swm-vmm halt did not reach a spinning guest"
		fi
	fi

	# The -t deadline fires on its own, and takes the socket with it.
	timeout 60 "$VMM" -d "$OUT" -t 1 -w "$WORK/vmm-alarm.sock" \
	    > "$WORK/vmm-alarm.log" 2>&1
	RC=$?
	if [ "$RC" -eq 0 ] && [ ! -e "$WORK/vmm-alarm.sock" ] && \
	    grep -q 'signal 14, stopping guest' "$WORK/vmm-alarm.log"; then
		pass "swm-vmm stops clean on its deadline, socket removed"
	else
		echo "    exit=$RC"
		tail -3 "$WORK/vmm-alarm.log" | sed 's/^/    /'
		fail "swm-vmm did not stop cleanly on its deadline"
	fi

	if [ ! -x "$WIRETEST" ]; then
		echo "  SKIP: vm_wire_test not built (make check-kernel builds it)"
	else
		# -t above this section's own worst-case wait budget: the
		# deadline is the backstop, never the reason a case ends.
		"$VMM" -d "$OUT" -t 400 -w "$WORK/vmm-wire.sock" \
		    > "$WORK/vmm-wire.log" 2>&1 &
		VPID=$!
		wait_log 'guest-std wire ready' "$WORK/vmm-wire.log" 300
		if grep -q 'virtio-mmio.*IRQ' "$WORK/vmm-wire.log"; then
			pass "swm-vmm wire: guest registered the window from the cmdline"
		else
			fail "guest never registered the virtio-mmio console"
		fi
		if [ -S "$WORK/vmm-wire.sock" ] && \
		    timeout 120 "$WIRETEST" "$WORK/vmm-wire.sock" \
		    > "$WORK/vmm-wire.out" 2>&1; then
			pass "swm-vmm wire: handshake + PONG over virtio-mmio"
		else
			sed 's/^/    /' "$WORK/vmm-wire.out" 2>/dev/null
			tail -5 "$WORK/vmm-wire.log" | sed 's/^/    /'
			fail "swm-vmm wire echo failed"
		fi
		if wait_log 'guest-std wire ok' "$WORK/vmm-wire.log" 50; then
			pass "swm-vmm wire: guest reports handshake on serial"
		else
			fail "swm-vmm guest never reported wire ok"
		fi

		# The peer hung up: the session is over, the guest stops.
		wait "$VPID"
		RC=$?
		VPID=""
		if [ "$RC" -eq 0 ] && [ ! -e "$WORK/vmm-wire.sock" ] && \
		    grep -q 'peer hung up, stopping guest' "$WORK/vmm-wire.log"; then
			pass "swm-vmm wire: the peer's hang-up ends the session"
		else
			echo "    exit=$RC"
			tail -3 "$WORK/vmm-wire.log" | sed 's/^/    /'
			fail "swm-vmm did not stop when its peer hung up"
		fi

		# Another uid may reach the socket inode; it may not attach.
		# The owner is still served afterwards.
		if ! sudo -n true 2>/dev/null || ! id nobody >/dev/null 2>&1; then
			echo "  SKIP: other-uid peer (needs passwordless sudo and nobody)"
		else
			"$VMM" -d "$OUT" -t 400 -w "$WORK/vmm-uid.sock" \
			    > "$WORK/vmm-uid.log" 2>&1 &
			VPID=$!
			wait_log 'guest-std wire ready' "$WORK/vmm-uid.log" 300
			cp "$WIRETEST" "$WORK/wt"
			chmod 755 "$WORK/wt"
			chmod 711 "$WORK"
			chmod 666 "$WORK/vmm-uid.sock"
			if timeout 60 sudo -n -u nobody "$WORK/wt" "$WORK/vmm-uid.sock" \
			    > "$WORK/vmm-uid.out" 2>&1; then
				fail "swm-vmm served a peer of another uid"
			elif wait_log "peer uid $(id -u nobody) refused" \
			    "$WORK/vmm-uid.log" 50; then
				pass "swm-vmm refuses a peer of another uid"
			else
				sed 's/^/    /' "$WORK/vmm-uid.out"
				tail -3 "$WORK/vmm-uid.log" | sed 's/^/    /'
				fail "other-uid peer failed for the wrong reason"
			fi
			chmod 700 "$WORK"
			if timeout 120 "$WIRETEST" "$WORK/vmm-uid.sock" \
			    > "$WORK/vmm-uid2.out" 2>&1; then
				pass "swm-vmm still serves its owner after the refusal"
			else
				sed 's/^/    /' "$WORK/vmm-uid2.out"
				fail "swm-vmm did not serve its owner after the refusal"
			fi
			wait "$VPID"
			VPID=""
		fi

		# TERM ends a session nobody attached to, cleanly.
		"$VMM" -d "$OUT" -t 400 -w "$WORK/vmm-term.sock" \
		    > "$WORK/vmm-term.log" 2>&1 &
		VPID=$!
		wait_log 'guest-std wire ready' "$WORK/vmm-term.log" 300
		kill -TERM "$VPID" 2>/dev/null
		wait "$VPID"
		RC=$?
		VPID=""
		if [ "$RC" -eq 0 ] && [ ! -e "$WORK/vmm-term.sock" ] && \
		    grep -q 'signal 15, stopping guest' "$WORK/vmm-term.log"; then
			pass "swm-vmm stops clean on TERM, socket removed"
		else
			echo "    exit=$RC"
			tail -3 "$WORK/vmm-term.log" | sed 's/^/    /'
			fail "swm-vmm did not stop cleanly on TERM"
		fi
	fi
fi

echo ""
echo "--- $PASS/$TOTAL passed ---"
[ "$FAIL" -gt 0 ] && exit 1
exit 0
