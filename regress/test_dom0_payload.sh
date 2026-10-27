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

# test_dom0_payload.sh -- the dom0 runs three programs: the check the
# package and image builds run (scripts/appliance/dom0-payload.sh),
# rule by rule.  A good package tree and a good image tree pass; each
# tree that breaks one rule is refused, and the refusal names it.  The
# real package, when one has been built, passes too.  No root.
#
# Usage: sh test_dom0_payload.sh [path/to/scrotwmos-*.xbps]

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/regress/tally.sh"
. "$ROOT/scripts/appliance/dom0-payload.sh"

PLAN=34
PKG=${1:-}
[ -z "$PKG" ] || [ ! -f "$PKG" ] ||
    PKG="$(cd "$(dirname "$PKG")" && pwd)/$(basename "$PKG")"

# The trees are made as the builds leave theirs: no one but the owner
# writes, whatever the caller's umask.
umask 022
WORK=$(mktemp -d /tmp/d0pay.XXXXXX)
[ -n "$WORK" ] && [ -d "$WORK" ] || exit 1
# A leg makes a directory unreadable: give it back before removing.
trap 'chmod -R u+rwx "$WORK" 2> /dev/null; rm -rf "$WORK"' EXIT
trap 'exit 1' INT TERM HUP

# Two small fully static ELFs, and a dynamic one to plant.
printf 'void _start(void) { for (;;) ; }\n' > "$WORK/s.c"
if ! cc -static -nostdlib -o "$WORK/static" "$WORK/s.c" 2> /dev/null; then
	skip "cannot build a static ELF fixture (cc -static -nostdlib)"
fi
printf 'int main(void) { return 0; }\n' > "$WORK/d.c"
cc -o "$WORK/dynamic" "$WORK/d.c" || skip "cannot build a dynamic ELF"

# good <dir> <package|image>: a tree that passes.
good() {
	rm -rf "$1"
	install -D -m 0755 "$WORK/static" "$1/usr/local/bin/swm-wl"
	install -D -m 0755 "$WORK/static" "$1/usr/local/bin/swm-vmm"
	install -D -m 0755 "$WORK/static" "$1/usr/local/bin/vmm-gfx"
	install -D -m 0644 /dev/null "$1/etc/scrotwmos/dom0.conf"
	# build/ empty: the world's kernel store mounts over it.
	mkdir -p "$1/usr/local/scripts" "$1/usr/local/build"
	# A script with no execute bit is data: nothing on the dom0 runs it.
	printf '#!/bin/sh\n' > "$1/usr/local/scripts/kernel-verify.sh"
	[ "$2" = image ] && ln -s usr/local/bin/swm-wl "$1/init"
	return 0
}

# refused <what> <kind> <pattern>: the tree at $T is refused, status 1,
# and the reason matches pattern.
refused() {
	_st=0
	_why=$(dom0_payload_why "$T" "$2") || _st=$?
	if [ "$_st" -eq 1 ] && printf '%s\n' "$_why" | grep -qE "$3"; then
		pass "refused: $1"
	else
		echo "    status $_st, said: ${_why:-nothing}"
		fail "refused: $1"
	fi
}

# passes <what> <kind>: the tree at $T passes, status 0, nothing said.
passes() {
	_st=0
	_why=$(dom0_payload_why "$T" "$2") || _st=$?
	if [ "$_st" -eq 0 ] && [ -z "$_why" ]; then
		pass "$1"
	else
		echo "    status $_st, said: $_why"
		fail "$1"
	fi
}

T=$WORK/t
good "$T" package
passes "a package tree of the three, data and a guest kernel passes" package
good "$T" image
passes "the same tree as an image, with /init, passes" image

good "$T" package; rm "$T/usr/local/bin/swm-vmm"
refused "swm-vmm missing" package 'swm-vmm is not there'
good "$T" package; ln -sf ../../../etc/scrotwmos/dom0.conf \
    "$T/usr/local/bin/swm-vmm.l" && rm "$T/usr/local/bin/swm-vmm" &&
    mv "$T/usr/local/bin/swm-vmm.l" "$T/usr/local/bin/swm-vmm"
refused "swm-vmm a link" package 'swm-vmm is not there'
good "$T" package; rm "$T/usr/local/bin/vmm-gfx"
refused "vmm-gfx missing" package 'vmm-gfx is not there'
good "$T" package; install -m 0755 "$WORK/dynamic" "$T/usr/local/bin/swm-wl"
refused "a dynamic swm-wl" package 'swm-wl is not fully static'
good "$T" package; install -m 0755 /dev/null "$T/usr/local/bin/swm-wl"
refused "a swm-wl that is no ELF" package 'swm-wl is not an ELF'
good "$T" package; install -D -m 0755 "$WORK/dynamic" "$T/usr/bin/sh"
refused "a third program" package 'execute bit.*usr/bin/sh'
good "$T" package; install -D -m 0644 "$WORK/static" "$T/usr/lib/x.so"
refused "an ELF with no execute bit" package 'ELF files.*usr/lib/x.so'
good "$T" package; chmod 0755 "$T/usr/local/scripts/kernel-verify.sh"
refused "a script made executable" package 'execute bit.*kernel-verify'
good "$T" package; chmod 0744 "$T/etc/scrotwmos/dom0.conf"
refused "an execute bit for the owner only" package 'execute bit.*dom0.conf'
good "$T" package; chmod 0654 "$T/etc/scrotwmos/dom0.conf"
refused "an execute bit for the group only" package 'execute bit.*dom0.conf'
good "$T" package; chmod 0645 "$T/etc/scrotwmos/dom0.conf"
refused "an execute bit for others only" package 'execute bit.*dom0.conf'
good "$T" package; chmod 4755 "$T/usr/local/bin/swm-wl"
refused "swm-wl setuid" package 'setuid or setgid.*swm-wl'
good "$T" package; mkdir -m 2755 "$T/usr/var"
refused "a setgid directory" package 'setuid or setgid.*usr/var'
good "$T" package; chmod 0775 "$T/usr/local/scripts"
refused "a directory the group may write" package 'may write.*usr/local/scripts'
good "$T" image; chmod 0757 "$T"
refused "a top others may write" image 'may write: \.$'
good "$T" package; chmod 0646 "$T/etc/scrotwmos/dom0.conf"
refused "a file others may write" package 'may write.*dom0.conf'
good "$T" package; mkfifo "$T/etc/fifo"
refused "a FIFO" package 'FIFO.*etc/fifo'
good "$T" package; ln -s /bin/sh "$T/usr/local/bin/sh"
refused "a link in the package" package 'link in the package.*bin/sh'
good "$T" image; ln -sf /bin/sh "$T/init"
refused "an /init naming anything but swm-wl" image 'links other than'
# A guest's kernel: MZ, and HdrS at 0x202.
good "$T" package; { printf 'MZ'; head -c 512 /dev/zero; printf 'HdrS'; } \
    > "$T/etc/scrotwmos/vmlinuz"
refused "a kernel image in the tree" package \
    'kernel image in the dom0.s tree.*vmlinuz'
good "$T" package; printf 'x' > "$T/usr/local/build/index"
refused "a file under usr/local/build, the kernel store's" package \
    'under usr/local/build.*index'
# Each detector alone: a PE with no bzImage header, and a bzImage header
# with no MZ at 0 (a plain bzImage's boot sector is not MZ).
good "$T" package; { printf 'MZ'; head -c 600 /dev/zero; } \
    > "$T/etc/scrotwmos/pe"
refused "a PE (MZ) alone" package 'kernel image in the dom0.s tree.*pe'
good "$T" package; { head -c 514 /dev/zero; printf 'HdrS'; } \
    > "$T/etc/scrotwmos/bz"
refused "a bzImage header (HdrS at 0x202) alone" package \
    'kernel image in the dom0.s tree.*bz'

# A name with a newline: a directory "swm-vmm<newline>." holding a
# program whose path spells two of the three's: the newline rule refuses
# it before any list is read.
good "$T" package
install -D -m 0755 "$WORK/dynamic" "$T/usr/local/bin/swm-vmm
./usr/local/bin/swm-wl" || fail "the newline fixture could not be made"
refused "a program named across a newline" package 'newline'
good "$T" package; : > "$T/etc/two
lines"
refused "any name with a newline" package 'newline'
# xbps runs a package's INSTALL through sh, as root, where it lays one.
good "$T" package; printf 'id\n' > "$T/INSTALL"
refused "an INSTALL at the package's top" package 'more than usr.*INSTALL'
# What cannot be read cannot be checked.
good "$T" package; install -D -m 0755 "$WORK/dynamic" "$T/usr/hid/prog"
chmod 0 "$T/usr/hid"
refused "a directory it cannot search" package 'can be read.*usr/hid'
chmod 0755 "$T/usr/hid"
good "$T" package; install -D -m 0200 "$WORK/static" "$T/usr/lib/x.so"
refused "a file it cannot read" package 'can be read.*x.so'
# A tool missing fails it, never passes it.
good "$T" package
mkdir -p "$WORK/bin"
for _t in find od sort tr grep head readlink sh; do
	ln -sf "$(command -v "$_t")" "$WORK/bin/$_t"
done
_st=0
_why=$(PATH=$WORK/bin; dom0_payload_why "$T" package) || _st=$?
if [ "$_st" -eq 1 ] && printf '%s\n' "$_why" | grep -q 'no readelf'; then
	pass "refused: readelf missing"
else
	echo "    status $_st, said: ${_why:-nothing}"
	fail "refused: readelf missing"
fi
# The builds call it under set -e: as a condition, it still decides.
good "$T" package
if sh -ec ". '$ROOT/scripts/appliance/dom0-payload.sh'
    if ! w=\$(dom0_payload_why '$T' package); then exit 1; fi"; then
	pass "under set -e a caller sees a good tree pass"
else
	fail "under set -e a caller sees a good tree pass"
fi
install -D -m 0755 "$WORK/dynamic" "$T/usr/bin/sh"
_st=0
sh -ec ". '$ROOT/scripts/appliance/dom0-payload.sh'
    if ! w=\$(dom0_payload_why '$T' package); then exit 7; fi" || _st=$?
if [ "$_st" -eq 7 ]; then
	pass "under set -e a caller sees a bad tree refused"
else
	echo "    exit $_st"
	fail "under set -e a caller sees a bad tree refused"
fi

# The real package, when there is one: what the builds make passes.
# A package older than the sources it is built from proves old code.
_stale=""
[ -z "$PKG" ] || [ ! -f "$PKG" ] ||
    _stale=$(cd "$ROOT" && find bin/swm-wl bin/vmm-gfx lib vmm \
	scripts/appliance -type f \( -name '*.[ch]' -o -name Makefile -o \
	-name '*.sh' \) -newer "$PKG" | head -1)
if [ -z "$PKG" ] || [ ! -f "$PKG" ]; then
	skip_note "no built package given (make pkg)" 1
elif ! command -v zstd > /dev/null 2>&1; then
	skip_note "no zstd to open the package with" 1
elif [ -n "$_stale" ]; then
	skip_note "the package is older than $_stale (make pkg)" 1
elif R=$WORK/real && mkdir -p "$R" &&
    ! { zstd -dcq "$PKG" | tar -C "$R" -xf - ./usr ./etc; }; then
	fail "the built package opens ($(basename "$PKG"))"
else
	_st=0
	_why=$(dom0_payload_why "$R" package) || _st=$?
	if [ "$_st" -eq 0 ] && [ -z "$_why" ]; then
		pass "the built package passes ($(basename "$PKG"))"
	else
		echo "    said: $_why"
		fail "the built package passes ($(basename "$PKG"))"
	fi
fi

tally_done
