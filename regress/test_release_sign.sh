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
# swmtool release sign, through the binary: swmtool-test, which pins the
# TEST keys (RFC 8032 test 1 the release key, test 2 the installer key),
# whose signify files are in signify/.  A dom0 kernel and an installer
# kernel signed, a key with a passphrase, and the header read back byte by
# byte where keys.h lays it (big-endian; the kernel after it, whole).
# Refused, exit 1, nothing written: the wrong passphrase, none given, a
# public key that is not the one pinned for the kind, a secret key that is
# not the public key's, a damaged key, a file that is not a key, a kernel
# empty or too big, an output already there.  A misuse exits 2.  swmtool
# release verify: the image signed, held to the kernel sent, the version
# and date asked for, the kind's pinned key; another kernel, version or
# date, the other kind's image and a changed signature refused.
#
# usage: sh test_release_sign.sh [swmtool-test]

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SWMTOOL="${1:-$ROOT/build/regress/swmtool-test}"
KEYS="$ROOT/regress/signify"

. "$ROOT/regress/tally.sh"
PLAN=41

[ -x "$SWMTOOL" ] || skip "no swmtool-test (make -C regress swmtool-test)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/relsign.XXXXXX")
[ -n "$WORK" ] && [ -d "$WORK" ] || exit 1
chmod 700 "$WORK"
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' INT TERM HUP
# A kernel of a fixed pattern, 4099 bytes: not a multiple of anything.
i=0
while [ $i -lt 4099 ]; do printf '%c' "$(( i % 10 ))"; i=$((i + 1)); done \
    > "$WORK/kernel"
: > "$WORK/empty"

# <file> <offset> <bytes>: the big-endian number there.
be() {
	od -An -tu1 -j "$2" -N "$3" "$1" |
	    awk '{ for (i = 1; i <= NF; i++) n = n * 256 + $i } END { print n }'
}

sign() {
	"$SWMTOOL" release sign "$@" 2>&1
}

R="-s $KEYS/test-release.sec -p $KEYS/test-release.pub"
I="-s $KEYS/test-installer.sec -p $KEYS/test-installer.pub"

# 1-4: a dom0 kernel, the key without a passphrase.
out=$(sign -r $R -v 7 -d 1700000000 -o "$WORK/dom0" "$WORK/kernel" \
    < /dev/null)
[ $? -eq 0 ] && [ -s "$WORK/dom0" ] &&
    pass "a dom0 kernel signed (exit 0)" || fail "no dom0 kernel" "$out"
[ "$(dd if="$WORK/dom0" bs=1 skip=64 count=4 2>/dev/null)" = SWMR ] &&
    [ "$(be "$WORK/dom0" 72 2)" -eq 3 ] &&
    pass "its header: SWMR, handoff 3" || fail "its header: not SWMR, 3" ""
[ "$(be "$WORK/dom0" 76 4)" -eq 7 ] &&
    [ "$(be "$WORK/dom0" 80 8)" -eq 1700000000 ] &&
    [ "$(be "$WORK/dom0" 112 8)" -eq 4099 ] &&
    pass "its header: version 7, the date, the kernel's length" ||
    fail "its header: version, date or length wrong" ""
tail -c +185 "$WORK/dom0" | cmp -s - "$WORK/kernel" &&
    pass "the kernel after the header, whole" ||
    fail "the kernel after the header is not the kernel" ""

# 5-6: an installer kernel, with the installer key.
out=$(sign -i $I -v 1 -d 0 -o "$WORK/inst" "$WORK/kernel" < /dev/null)
[ $? -eq 0 ] && [ -s "$WORK/inst" ] &&
    pass "an installer kernel signed (exit 0)" ||
    fail "no installer kernel" "$out"
[ "$(be "$WORK/inst" 72 2)" -eq 0 ] &&
    pass "its header: no handoff" || fail "its header has a handoff" ""

# 6c: the version as release/VERSION writes it, a.b.c, packed (keys.h):
# 1.2.3 is 66051.
out=$(sign -i $I -v 1.2.3 -d 0 -o "$WORK/abc" "$WORK/kernel" < /dev/null)
[ $? -eq 0 ] && [ "$(be "$WORK/abc" 76 4)" -eq 66051 ] &&
    pass "a version a.b.c: signed, packed (1.2.3 is 66051)" ||
    fail "a version a.b.c not taken, or not packed" "$out"

# 7: the release key with its passphrase on stdin.
out=$(echo regress | sign -r -s "$KEYS/test-release-pass.sec" \
    -p "$KEYS/test-release.pub" -v 1 -d 0 -o "$WORK/pass" "$WORK/kernel")
[ $? -eq 0 ] && [ -s "$WORK/pass" ] &&
    pass "a key with a passphrase, the passphrase read (exit 0)" ||
    fail "no kernel signed with the passphrase" "$out"

# 8-18: refused, exit 1, nothing written: no output, and nothing of its
# own left beside it.
refused() {
	_what=$1 _why=$2
	shift 2
	out=$("$@")
	_rc=$?
	if [ $_rc -eq 1 ] && [ -z "$(ls "$WORK" | grep '^no')" ] &&
	    { [ -z "$_why" ] || echo "$out" | grep -q "$_why"; }; then
		pass "$_what: refused (exit 1), nothing written"
	else
		fail "$_what: exit $_rc" "$out"
	fi
}
refused "the wrong passphrase" "the wrong passphrase" sh -c 'echo regres |
    "$0" release sign -r -s "$1/test-release-pass.sec" \
    -p "$1/test-release.pub" -v 1 -d 0 -o "$2/no" "$2/kernel" 2>&1' \
    "$SWMTOOL" "$KEYS" "$WORK"
refused "no passphrase" "no passphrase" sign -r \
    -s "$KEYS/test-release-pass.sec" -p "$KEYS/test-release.pub" \
    -v 1 -d 0 -o "$WORK/no" "$WORK/kernel" < /dev/null
refused "-r with the installer key" "not pinned release key" \
    sign -r $I -v 1 -d 0 -o "$WORK/no" "$WORK/kernel"
refused "-i with the release key" "not pinned installer key" \
    sign -i $R -v 1 -d 0 -o "$WORK/no" "$WORK/kernel"
refused "the installer key's secret, the release key's public" \
    "not secret key" sign -r -s "$KEYS/test-installer.sec" \
    -p "$KEYS/test-release.pub" -v 1 -d 0 -o "$WORK/no" "$WORK/kernel"
# A checksum byte of the key changed (base64 character 33: byte 24).
awk 'NR == 2 { c = substr($0, 33, 1)
    $0 = substr($0, 1, 32) (c == "A" ? "B" : "A") substr($0, 34) }
    { print }' "$KEYS/test-release.sec" > "$WORK/bad.sec"
refused "a damaged key" "a damaged key" sign -r -s "$WORK/bad.sec" \
    -p "$KEYS/test-release.pub" -v 1 -d 0 -o "$WORK/no" "$WORK/kernel"
refused "-p a secret key" "not a signify public key" sign -r \
    -s "$KEYS/test-release.sec" -p "$KEYS/test-release.sec" -v 1 -d 0 \
    -o "$WORK/no" "$WORK/kernel"
refused "an empty kernel" "" sign -r $R -v 1 -d 0 -o "$WORK/no" \
    "$WORK/empty"
truncate -s 600M "$WORK/huge"
refused "a kernel past the stub's blob" "" sign -r $R -v 1 -d 0 \
    -o "$WORK/no" "$WORK/huge"
rm -f "$WORK/huge"
refused "a kernel not there" "" sign -r $R -v 1 -d 0 -o "$WORK/no" \
    "$WORK/none"
cp "$WORK/dom0" "$WORK/keep"
out=$(sign -r $R -v 1 -d 0 -o "$WORK/dom0" "$WORK/kernel")
[ $? -eq 1 ] && cmp -s "$WORK/dom0" "$WORK/keep" &&
    [ -z "$(ls "$WORK" | grep '^dom0\.')" ] &&
    pass "an output already there: refused (exit 1), kept, no spare" ||
    fail "an output already there" "$out"

# 19-29: misuse, exit 2.
misuse() {
	_what=$1
	shift
	out=$(sign "$@")
	[ $? -eq 2 ] && [ -z "$(ls "$WORK" | grep '^no')" ] &&
	    pass "$_what: a misuse (exit 2)" || fail "$_what" "$out"
}
misuse "neither -r nor -i" $R -v 1 -d 0 -o "$WORK/no" "$WORK/kernel"
misuse "both -r and -i" -r -i $R -v 1 -d 0 -o "$WORK/no" "$WORK/kernel"
misuse "a version not a number" -r $R -v 1x -d 0 -o "$WORK/no" \
    "$WORK/kernel"
misuse "a version past 32 bits" -r $R -v 4294967296 -d 0 -o "$WORK/no" \
    "$WORK/kernel"
misuse "a version a.b.c with b past 255" -r $R -v 1.256.0 -d 0 \
    -o "$WORK/no" "$WORK/kernel"
misuse "a version a.b, not a.b.c" -r $R -v 1.2 -d 0 -o "$WORK/no" \
    "$WORK/kernel"
misuse "a version a.b.c.d" -r $R -v 1.2.3.4 -d 0 -o "$WORK/no" \
    "$WORK/kernel"
misuse "a date not a number" -r $R -v 1 -d yesterday -o "$WORK/no" \
    "$WORK/kernel"
misuse "no -s" -r -p "$KEYS/test-release.pub" -v 1 -d 0 -o "$WORK/no" \
    "$WORK/kernel"
misuse "no -p" -r -s "$KEYS/test-release.sec" -v 1 -d 0 -o "$WORK/no" \
    "$WORK/kernel"
misuse "no -o" -r $R -v 1 -d 0 "$WORK/kernel"
misuse "an option twice" -r $R -v 1 -v 2 -d 0 -o "$WORK/no" \
    "$WORK/kernel"
misuse "no kernel" -r $R -v 1 -d 0 -o "$WORK/no"
misuse "two kernels" -r $R -v 1 -d 0 -o "$WORK/no" "$WORK/kernel" \
    "$WORK/kernel"

# swmtool release verify: what a signer sent back, held to the kernel
# sent, the version and date asked for, and the pinned key of the kind.
ver() {
	"$SWMTOOL" release verify "$@" 2>&1
}
out=$(ver -r -v 7 -d 1700000000 -m "$WORK/kernel" "$WORK/dom0")
[ $? -eq 0 ] && pass "verify: the dom0 kernel (exit 0)" ||
    fail "verify: the dom0 kernel" "$out"
out=$(ver -i -v 1 -d 0 -m "$WORK/kernel" "$WORK/inst")
[ $? -eq 0 ] && pass "verify: the installer kernel (exit 0)" ||
    fail "verify: the installer kernel" "$out"
printf x >> "$WORK/kernel2" && cat "$WORK/kernel" >> "$WORK/kernel2"
vrefused() {
	_what=$1 _why=$2
	shift 2
	out=$(ver "$@")
	_rc=$?
	if [ $_rc -eq 1 ] && echo "$out" | grep -q "$_why"; then
		pass "verify: $_what: refused (exit 1)"
	else
		fail "verify: $_what: exit $_rc" "$out"
	fi
}
vrefused "another kernel than the one sent" "another image" \
    -r -v 7 -d 1700000000 -m "$WORK/kernel2" "$WORK/dom0"
vrefused "another version" "does not verify" \
    -r -v 8 -d 1700000000 -m "$WORK/kernel" "$WORK/dom0"
vrefused "another date" "does not verify" \
    -r -v 7 -d 1700000001 -m "$WORK/kernel" "$WORK/dom0"
vrefused "the installer's image as a dom0 kernel" "does not verify" \
    -r -v 1 -d 0 -m "$WORK/kernel" "$WORK/inst"
cp "$WORK/dom0" "$WORK/bad"
# The signature's fourth byte flipped, not set: a signature is random,
# and one in 256 has that byte already at any value set.
printf "\\$(printf %o $(($(be "$WORK/bad" 3 1) ^ 1)))" |
    dd of="$WORK/bad" bs=1 seek=3 conv=notrunc 2>/dev/null
vrefused "a signature changed" "does not verify" \
    -r -v 7 -d 1700000000 -m "$WORK/kernel" "$WORK/bad"
out=$(ver -r -v 7 -d 1700000000 "$WORK/dom0")
[ $? -eq 2 ] && pass "verify: no -m: a misuse (exit 2)" ||
    fail "verify: no -m" "$out"

tally_done
