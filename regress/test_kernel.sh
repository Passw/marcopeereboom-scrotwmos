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

command -v qemu-system-aarch64 >/dev/null 2>&1 || \
    skip "qemu-system-aarch64 not installed"
[ "$(uname -m)" = "aarch64" ] || skip "aarch64 only for now"
[ -f "$OUT/index" ] || skip "no kernel artifacts (build with: make kernel)"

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
timeout 180 qemu-system-aarch64 -M virt -cpu max -m 512 \
    -nographic -no-reboot -kernel "$OUT/$BLOB" \
    > "$WORK/serial.log" 2>&1 || true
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

echo ""
echo "--- $PASS/$TOTAL passed ---"
[ "$FAIL" -gt 0 ] && exit 1
exit 0
