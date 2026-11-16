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
# absolute, so the name is one from either place; and each object keeps
# the command that made it (if_changed, mk/cc.mk), so one built before
# that, whose dependency file may still name it the old way, has none and
# is built again once, and then not again.  regress's virtqueue.o, into a
# build tree of its own, is the case.  Each make is run and what it
# compiled read: a target that names FORCE is always out of date to
# make -q.
#
# usage: test_dep_names.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
. "$ROOT/regress/tally.sh"
PLAN=5
unset MAKEFLAGS MFLAGS

W=$(cd "$(mktemp -d "${TMPDIR:-/tmp}/depnames.XXXXXX")" && pwd -P)
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
# The build tree as a make run in regress/ by hand names it, relative.
REL=$(realpath --relative-to="$ROOT/regress" "$W/b")
OBJ=$W/b/regress/obj/virtqueue.o

# Every Makefile below the top that writes dependency files, run where it
# is with a relative BUILDDIR, has the absolute one.  VERSION_FILE as the
# top gives it (mk/version.mk): swm-wl and swm-x11 refuse a make without.
printf "0.0.1 2026-01-01\n" > "$W/version"
bad=
for m in $(cd "$ROOT" && grep -lF -- '-MMD' */Makefile */*/Makefile); do
	d=$(dirname "$m")
	r=$(realpath --relative-to="$ROOT/$d" "$W/b")
	got=$(cd "$ROOT/$d" && make -s BUILDDIR="$r" \
	    VERSION_FILE="$W/version" \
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

# made OBJ [make args]: the top's make (an absolute BUILDDIR) run; 0 when
# it compiled OBJ, 1 when it did not, 2 when it failed.
made() {
	_o=$1
	shift
	make -C "$ROOT/regress" BUILDDIR="$W/b" "$@" "$_o" > "$W/made.log" 2>&1 ||
	    { tail -3 "$W/made.log" | sed 's/^/    /'; return 2; }
	grep -q -- "-o $_o " "$W/made.log"
}

# vmm.h changed: the top's make builds it again.
if [ ! -s "$OBJ" ]; then
	fail "no virtqueue.o: a changed vmm.h cannot be checked"
elif made "$OBJ" -W ../vmm/vmm.h; then
	pass "vmm.h changed, the top's make builds the object again"
else
	fail "vmm.h changed, the top's make leaves the object"
fi

# An object from before command tracking: its dependency file naming it
# the old, relative way, so that no rule of it is read, and no command
# kept.  Built again once; then, nothing changed, not again.
if [ -s "$OBJ" ] &&
    sed "1s|^$OBJ:|$REL/regress/obj/virtqueue.o:|" "${OBJ%.o}.d" > "$W/d" &&
    cat "$W/d" > "${OBJ%.o}.d" && rm -f "$OBJ.cmd" && touch "$OBJ" &&
    made "$OBJ"; then
	pass "an old object, its command not kept, is built again"
else
	fail "an old object, its command not kept, is left as it was"
fi
made "$OBJ"
if [ $? -eq 1 ]; then
	pass "and then, nothing changed, the next make leaves it"
else
	fail "nothing changed, the next make builds it again"
fi

tally_done
