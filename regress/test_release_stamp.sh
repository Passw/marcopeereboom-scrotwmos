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
# again, then the TEST key, then real keys: each change rebuilds it, the
# binary says when it has no key, and only the TEST key's carries the
# verifier's probes; no change rebuilds nothing.  The stub, built with the
# TEST key, then with none, refuses to build (#error) rather than keep the
# key it had; so does swminstall.  One key per purpose: one key given as
# both, however spelled (0X, short hex, decimal, octal), refuses to build;
# a test key passed by value, or in the other's role, still says TEST; a
# key changed under the same name rebuilds.
#
# usage: test_release_stamp.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
PLAN=18
# The rows read the compile lines: a caller's make -s must not hide them.
unset MAKEFLAGS MFLAGS

# The test keys as their .pub files have them (a key is passed on as its
# base64 line), and two keys that are no test key.
TEST_RELEASE_PK=$(sed -n 2p "$ROOT/regress/signify/test-release.pub")
TEST_INSTALLER_PK=$(sed -n 2p "$ROOT/regress/signify/test-installer.pub")
# <octal byte> <octal keynum byte>: the base64 line of a signify key whose
# keynum is 8 of the second and whose key is 32 of the first.
line_of() {
	{ printf Ed
	  i=0; while [ $i -lt 8 ]; do printf "\\$2"; i=$((i + 1)); done
	  i=0; while [ $i -lt 32 ]; do printf "\\$1"; i=$((i + 1)); done
	} | base64 -w0
}
OTHER_PK=$(line_of 021 001)
OTHER2_PK=$(line_of 042 001)
# The test release key's 32 bytes under another keynum: the same key.
RENUMBERED=$(printf '%s\n' "$TEST_RELEASE_PK" | base64 -d | {
	dd bs=1 count=2 2>/dev/null
	printf '\001\002\003\004\005\006\007\010'
	dd bs=1 count=8 of=/dev/null 2>/dev/null; cat; } | base64 -w0)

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

# <key> <log> [var=value ...]: build swmtool with RELEASE_KEY=<key> and
# the rest; the make output in log.
build() {
	_k=$1 _l=$2
	shift 2
	make -C "$ROOT/installer" BUILDDIR="$W/b" RELEASE_KEY="$_k" \
	    PROG_FILE="$W/swmtool" "$@" > "$_l" 2>&1
}
# libkeys is the caller's to build (installer/Makefile): once, into the
# scratch tree, before any swmtool.
make -C "$ROOT/lib/libkeys" BUILDDIR="$W/b" > "$W/libkeys.log" 2>&1 ||
    { cat "$W/libkeys.log"; exit 1; }
# Did the build in log compile swmtool's key (appliance.c, the one source
# that reads it; the rest are objects every swmtool shares)?
compiled() { grep -q -- '-c -o .*\.appliance\.o appliance\.c' "$1"; }
# What the binary says of its key.
says() { "$W/swmtool" install --dry-run -S "$W/sys" "$W/a.conf" 2>&1; }

build test "$W/m1" && ! says | grep -q "no release key" &&
    pass "swmtool with the TEST key: built, a key it has" ||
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
    ! says | grep -q "no release key" && grep -q "mnt\.probe" "$W/swmtool" &&
    pass "changed back to the TEST key: rebuilt, and it has it" ||
    fail "a change back to the TEST key did not rebuild"
# Real keys (no test key's bytes): no TEST, no probes.
build "" "$W/m5" RELEASE_PK="$OTHER_PK" INSTALLER_PK="$OTHER2_PK" &&
    compiled "$W/m5" && ! grep -q "TEST" "$W/m5" &&
    ! says | grep -qE "TEST|no release key" &&
    pass "swmtool with a real key: rebuilt, and it says no TEST" ||
    { tail -5 "$W/m5"; fail "swmtool with a real key"; }
! grep -q "mnt\.probe" "$W/swmtool" &&
    pass "a real key's swmtool carries no probe" ||
    fail "a real key's swmtool carries the probes"


# The stub is x86_64 EFI, built with x86 flags: its 11 rows need that host.
if [ "$(uname -m)" != x86_64 ]; then
	skip_note "the stub is x86_64 EFI; this host is $(uname -m)" 11
	tally_done
fi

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
# The keys are compared as their 32 bytes: the release key's line, and the
# release key under another keynum, is still the release key, and the build
# refuses it as the installer key; a line that is no signify key refuses.
# <what> <line>: the release key so spelled as the installer key.
one_key() {
	if make -C "$ROOT/bin/swmstub" BUILDDIR="$W/s" RELEASE_KEY=test \
	    INSTALLER_PK="$2" > "$W/one" 2>&1; then
		fail "one key as both, $1, was taken"
	elif grep -q "one key: one per purpose" "$W/one"; then
		pass "one key as both keys, $1, refuses to build"
	else
		tail -5 "$W/one"
		fail "one key as both, $1, failed for another reason"
	fi
}
one_key "its own line" "$TEST_RELEASE_PK"
one_key "under another keynum" "$RENUMBERED"
if make -C "$ROOT/bin/swmstub" BUILDDIR="$W/s" RELEASE_KEY=test \
    INSTALLER_PK=RWQBAQ > "$W/bad" 2>&1; then
	fail "a line that is no signify key was taken"
else
	grep -q "not a signify public key" "$W/bad" &&
	    pass "a line that is no signify key refuses to build" ||
	    { tail -5 "$W/bad"; fail "a bad line failed for another reason"; }
fi
# A test key is one by its bytes, however it was named: passed by value,
# no RELEASE_KEY, it still says TEST at compile time -- the release key, the
# installer key, and the release key in the installer's role.
# <what> <dir> <object> <var=key>
by_value() {
	make -C "$ROOT/bin/swmstub" BUILDDIR="$W/$2" RELEASE_KEY= "$4" \
	    "$W/$2/swmstub/$3" > "$W/$2.log" 2>&1 &&
	    grep -q "building with a TEST key" "$W/$2.log" &&
	    pass "$1 by value still says TEST" ||
	    { tail -5 "$W/$2.log"; fail "$1 by value built as a real one"; }
}
by_value "the test release key" v1 key-release.o RELEASE_PK="$RENUMBERED"
by_value "the test installer key" v2 key-installer.o \
    INSTALLER_PK="$TEST_INSTALLER_PK"
by_value "the test release key as the installer key" v3 key-installer.o \
    INSTALLER_PK="$TEST_RELEASE_PK"
# The stamp holds the keys: a key changed under the same name rebuilds what
# bakes it in -- the compile of key.c into it is in the log.
make -C "$ROOT/bin/swmstub" BUILDDIR="$W/r" RELEASE_KEY=test \
    "$W/r/swmstub/key-installer.o" > "$W/s6" 2>&1 &&
    make -C "$ROOT/bin/swmstub" BUILDDIR="$W/r" RELEASE_KEY=test \
    INSTALLER_PK="$OTHER_PK" "$W/r/swmstub/key-installer.o" > "$W/s7" 2>&1 &&
    grep -q -- "-c -o .*/key-installer\.o key\.c" "$W/s7" &&
    pass "a key changed under the same name rebuilds" ||
    { tail -n 5 "$W/s6" "$W/s7"
      fail "a key changed under the same name did not rebuild"; }

tally_done
