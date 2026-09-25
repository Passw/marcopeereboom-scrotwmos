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
# had; so does swminstall.  One key per purpose: one key given as both,
# however spelled, refuses to build; a test key passed by value still says
# TEST; a key changed under the same name rebuilds.
#
# usage: test_release_stamp.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=12

# The test release key as release.mk has it, and a key that is no test key.
TEST_RELEASE_PK=$(sed -n 's/^TEST_RELEASE_PK = //p' "$ROOT/lib/libkeys/release.mk")
OTHER_PK={0x11$(i=1; while [ $i -lt 32 ]; do printf ',0x11'; i=$((i + 1)); done)}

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
	grep -q "SWM_PINNED_PK undefined" "$W/s2" &&
	    pass "the stub with no key refuses to build, not keep the old" ||
	    { tail -5 "$W/s2"; fail "the stub failed for another reason"; }
fi

# One key per purpose (release.mk): swminstall's key object is built too,
# and refuses with no key of its own.
make -C "$ROOT/bin/swmstub" BUILDDIR="$W/s" RELEASE_KEY= \
    "$W/s/swmstub/swminstall.efi" > "$W/s3" 2>&1
grep -q "SWM_PINNED_PK undefined" "$W/s3" &&
    pass "swminstall with no key refuses to build" ||
    { tail -5 "$W/s3"; fail "swminstall built with no key"; }
# The keys are compared as bytes: the release key written in upper case and
# with blanks is still the release key, and the build refuses it as the
# installer key.
UPPER=$(printf '%s' "$TEST_RELEASE_PK" | tr a-f A-F | sed 's/,/, /g')
if make -C "$ROOT/bin/swmstub" BUILDDIR="$W/s" RELEASE_KEY=test \
    INSTALLER_PK="$UPPER" > "$W/s4" 2>&1; then
	fail "one key given as both, spelled apart, was taken"
else
	grep -q "one key: one per purpose" "$W/s4" &&
	    pass "one key as both keys, spelled apart, refuses to build" ||
	    { tail -5 "$W/s4"; fail "the equal keys failed for another reason"; }
fi
# A test key is one by its bytes, however it was named: passed by value,
# no RELEASE_KEY, it still says TEST at compile time.
make -C "$ROOT/bin/swmstub" BUILDDIR="$W/v" RELEASE_KEY= \
    RELEASE_PK="$UPPER" "$W/v/swmstub/key-release.o" > "$W/s5" 2>&1 &&
    grep -q "building with a TEST key" "$W/s5" &&
    pass "the test key by value still says TEST" ||
    { tail -5 "$W/s5"; fail "the test key by value built as a real one"; }
# The stamp holds the keys' bytes: a key changed under the same name
# rebuilds what bakes it in.
make -C "$ROOT/bin/swmstub" BUILDDIR="$W/r" RELEASE_KEY=test \
    "$W/r/swmstub/key-installer.o" > /dev/null 2>&1
make -C "$ROOT/bin/swmstub" BUILDDIR="$W/r" RELEASE_KEY=test \
    INSTALLER_PK="$OTHER_PK" "$W/r/swmstub/key-installer.o" > "$W/s6" 2>&1 &&
    grep -q "key-installer\.o" "$W/s6" &&
    pass "a key changed under the same name rebuilds" ||
    { tail -5 "$W/s6"; fail "a key changed under the same name did not rebuild"; }

tally_done
