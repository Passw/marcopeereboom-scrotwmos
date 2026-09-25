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
# test_release_stamp.sh -- a change of RELEASE_KEY rebuilds what bakes the
# key in, and only a change does (lib/libkeys/release.mk).  swmtool, built
# into a build tree of its own, with the TEST key, then none, then none
# again, then the TEST key: each change rebuilds it and the binary says
# which key it has, and only the TEST key's carries the verifier's
# probes; no change rebuilds nothing.  The stub, built with the TEST key,
# then with none, refuses to build (#error) rather than keep the key it
# had.
#
# usage: test_release_stamp.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=8

W=$(mktemp -d "${TMPDIR:-/tmp}/relstamp.XXXXXX")
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
# A fixture disk and an answer with worlds: the key is said before the
# release directory is read, so none is needed.
mkdir -p "$W/sys/sdz"
echo 134217728 > "$W/sys/sdz/size"
echo 0 > "$W/sys/sdz/removable"
printf '%s\n' "base = dom0" "keyboard = us" "disk = /dev/sdz" \
    "timezone = UTC" "world[ab] = ab" "world_users[ab] = a,b" > "$W/a.conf"

# <key> <log>: build swmtool with RELEASE_KEY=<key>; the make output in log.
build() {
	make -C "$ROOT/installer" BUILDDIR="$W/b" RELEASE_KEY="$1" \
	    PROG="$W/swmtool" > "$2" 2>&1
}
# Did the build in log compile swmtool?
compiled() { grep -q 'swmtool\.c' "$1"; }
# What the binary says of its key.
says() { "$W/swmtool" install --dry-run -S "$W/sys" "$W/a.conf" 2>&1; }

build test "$W/m1" && says | grep -q "the TEST release key" &&
    pass "swmtool with the TEST key says so" ||
    { cat "$W/m1"; fail "swmtool with the TEST key"; }
grep -q "mnt\.probe" "$W/swmtool" &&
    pass "the TEST key's swmtool carries the verifier's probes" ||
    fail "the TEST key's swmtool has no probes"
build "" "$W/m2" && compiled "$W/m2" &&
    says | grep -q "built with no release key" &&
    pass "RELEASE_KEY changed to none: rebuilt, and it has none" ||
    fail "a change to no key did not rebuild"
! grep -q "mnt\.probe" "$W/swmtool" &&
    pass "any other build carries no probe" ||
    fail "a build without the TEST key carries the probes"
build "" "$W/m3" && ! compiled "$W/m3" &&
    pass "RELEASE_KEY unchanged: nothing rebuilt" ||
    fail "an unchanged key rebuilt swmtool"
build test "$W/m4" && compiled "$W/m4" &&
    says | grep -q "the TEST release key" &&
    pass "changed back to the TEST key: rebuilt, and it has it" ||
    fail "a change back to the TEST key did not rebuild"

make -C "$ROOT/bin/swmstub" BUILDDIR="$W/s" RELEASE_KEY=test > "$W/s1" 2>&1 &&
    pass "the stub builds with the TEST key" ||
    { tail -5 "$W/s1"; fail "the stub did not build with the TEST key"; }
if make -C "$ROOT/bin/swmstub" BUILDDIR="$W/s" RELEASE_KEY= > "$W/s2" 2>&1
then
	fail "the stub kept the TEST key when the build named none"
else
	grep -q "SWMSTUB_RELEASE_PK undefined" "$W/s2" &&
	    pass "the stub with no key refuses to build, not keep the old" ||
	    { tail -5 "$W/s2"; fail "the stub failed for another reason"; }
fi

tally_done
