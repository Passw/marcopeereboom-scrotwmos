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
[ -n "$QEMU" ] || skip "no qemu system emulator for $ARCH"
[ -f "$OUT/index" ] || skip "no kernel artifacts (build with: make kernel)"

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
cleanup() { rm -rf "$WORK"; }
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
run_qemu "$OUT/$BLOB" "$WORK/serial.log" || true
if grep -q 'guest-std hello' "$WORK/serial.log"; then
	pass "guest-std boots: hello on serial"
else
	tail -10 "$WORK/serial.log" | sed 's/^/    /'
	fail "no hello from guest (TCG boot)"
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

WIRETEST="$ROOT/build/regress/vm_wire_test"
if [ ! -x "$WIRETEST" ]; then
	echo "  SKIP: vm_wire_test not built (make check-kernel builds it)"
else
	QPID=""
	run_qemu "$OUT/$BLOB" "$WORK/wire-serial.log" \
	    -device virtio-serial-pci \
	    -chardev socket,id=c0,path="$WORK/wire.sock",server=on,wait=off \
	    -device virtconsole,chardev=c0 &
	QPID=$!

	# Wait for the agent to reach raw mode; bytes sent to the
	# cooked tty before that would be echoed and mangled.
	_i=0
	while [ $_i -lt 300 ]; do
		[ -S "$WORK/wire.sock" ] && \
		    grep -q 'guest-std wire ready' "$WORK/wire-serial.log" \
		    2>/dev/null && break
		sleep 0.1
		_i=$((_i + 1))
	done

	if [ -S "$WORK/wire.sock" ] && \
	    timeout 120 "$WIRETEST" "$WORK/wire.sock" \
	    > "$WORK/wire.out" 2>&1; then
		pass "wire: handshake + PONG over virtio-console"
	else
		sed 's/^/    /' "$WORK/wire.out" 2>/dev/null
		tail -5 "$WORK/wire-serial.log" | sed 's/^/    /'
		fail "wire echo failed"
	fi

	_i=0
	while [ $_i -lt 50 ]; do
		grep -q 'guest-std wire ok' "$WORK/wire-serial.log" && break
		sleep 0.1
		_i=$((_i + 1))
	done
	if grep -q 'guest-std wire ok' "$WORK/wire-serial.log"; then
		pass "wire: guest reports handshake on serial"
	else
		fail "guest never reported wire ok"
	fi

	kill "$QPID" 2>/dev/null
	wait "$QPID" 2>/dev/null
fi

# ── our own loader (KVM) ────────────────────────────────────────────

VMM="$ROOT/build/vmm/swm-vmm"
if [ ! -e /dev/kvm ] || [ ! -x "$VMM" ]; then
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
fi

echo ""
echo "--- $PASS/$TOTAL passed ---"
[ "$FAIL" -gt 0 ] && exit 1
exit 0
