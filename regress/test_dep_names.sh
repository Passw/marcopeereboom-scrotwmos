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
# test_dep_names.sh -- an object's dependency file (-MMD) names it as the
# make that built it named it.  The top Makefile passes an absolute
# BUILDDIR; a make run by hand in a subdirectory took ../build, and an
# object built there carried rules the top's make never read, so a header
# changed after it did not build it again (regress's virtqueue.o and
# vmm/vmm.h).  Each Makefile that writes dependency files makes BUILDDIR
# absolute, so the name is one from either place; and each object takes
# its Makefile, so one built before that, whose dependency file still
# names it the old way, is built again once.  regress's virtqueue.o, into
# a build tree of its own, is the case.
#
# usage: test_dep_names.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
. "$ROOT/regress/tally.sh"
PLAN=4
unset MAKEFLAGS MFLAGS

W=$(cd "$(mktemp -d "${TMPDIR:-/tmp}/depnames.XXXXXX")" && pwd -P)
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
# The build tree as a make run in regress/ by hand names it, relative.
REL=$(realpath --relative-to="$ROOT/regress" "$W/b")
OBJ=$W/b/regress/obj/virtqueue.o

# Every Makefile below the top that writes dependency files, run where it
# is with a relative BUILDDIR, has the absolute one.
bad=
for m in $(cd "$ROOT" && grep -lF -- '-MMD' */Makefile */*/Makefile); do
	d=$(dirname "$m")
	r=$(realpath --relative-to="$ROOT/$d" "$W/b")
	got=$(cd "$ROOT/$d" && make -s BUILDDIR="$r" \
	    --eval 'swm-bd: ; @echo $(BUILDDIR)' swm-bd 2> /dev/null)
	[ "$got" = "$W/b" ] || bad="$bad $d"
done
if [ -z "$bad" ]; then
	pass "each Makefile that writes dependency files has BUILDDIR absolute"
else
	fail "BUILDDIR is not absolute in:$bad"
fi

# Built in regress/ with the relative tree, as a hand run builds it: its
# dependency file names it by the absolute path, and lists vmm.h.
if ! (cd "$ROOT/regress" && make BUILDDIR="$REL" "$OBJ") > "$W/build.log" \
    2>&1; then
	tail -3 "$W/build.log" | sed 's/^/    /'
	fail "virtqueue.o did not build in regress/ with a relative BUILDDIR"
elif head -1 "${OBJ%.o}.d" | grep -q "^$OBJ:" &&
    grep -q '\.\./vmm/vmm\.h' "${OBJ%.o}.d"; then
	pass "the dependency file names the object by its absolute path"
else
	head -1 "${OBJ%.o}.d" | sed 's/^/    /'
	fail "the dependency file names the object as the make in regress/ did"
fi

# The top's make (an absolute BUILDDIR) with vmm.h changed builds it again
# (-q: 1 when the target is out of date, 0 when not, 2 on an error).
make -q -C "$ROOT/regress" BUILDDIR="$W/b" -W ../vmm/vmm.h "$OBJ" \
    > /dev/null 2>&1
rv=$?
if [ ! -s "$OBJ" ]; then
	fail "no virtqueue.o: a changed vmm.h cannot be checked"
elif [ "$rv" -eq 1 ]; then
	pass "vmm.h changed, the top's make builds the object again"
else
	fail "vmm.h changed, the top's make leaves the object (make -q: $rv)"
fi

# An object built before its Makefile changed, its dependency file naming
# it the old, relative way, so that no rule of it is read: the changed
# Makefile builds it again.
rv=
[ -s "$OBJ" ] &&
    sed "1s|^$OBJ:|$REL/regress/obj/virtqueue.o:|" "${OBJ%.o}.d" > "$W/d" &&
    cat "$W/d" > "${OBJ%.o}.d" && touch "$OBJ" && {
	make -q -C "$ROOT/regress" BUILDDIR="$W/b" -W Makefile "$OBJ" \
	    > /dev/null 2>&1
	rv=$?
}
if [ -z "$rv" ]; then
	fail "no virtqueue.o: an old dependency file cannot be checked"
elif [ "$rv" -eq 1 ]; then
	pass "an old dependency file's object is built again on its Makefile"
else
	fail "a changed Makefile leaves an object with an old dependency file" \
	    "(make -q: $rv)"
fi

tally_done
