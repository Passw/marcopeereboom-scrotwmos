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
# test_agent_deps.sh -- each object a static agent links (bin/scrotwmd's
# build/agent/scrotwmd.full and swm-screen.full) is built again when a
# header it includes changes or the dom0 prefix is built again: its
# dependency file (-MMD) is read and the prefix's stamp is one of its
# prerequisites.  swm-screen's screen.o and screen_draw.o had neither: a
# build on a tree that held them from before bus minor 13 linked them,
# their struct bus_conn and bus_msg 160 bytes short, with a libbus built
# again for the new size.  libbus wrote past the screen's bus into the
# globals after it, and the screen VM's PID 1 took a general protection
# fault, the guest a panic (its VMM's exit 4), again and again.  Asked
# of make's database (make -p), with a dependency file put beside each
# object that names a header of the test's own.
#
# usage: test_agent_deps.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
. "$ROOT/regress/tally.sh"
PLAN=3
unset MAKEFLAGS MFLAGS

W=$(cd "$(mktemp -d "${TMPDIR:-/tmp}/agentdeps.XXXXXX")" && pwd -P)
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM HUP
A=$W/b/agent
STAMP=$W/b/dom0/.prefix-done
HDR=$W/agent-deps-probe.h

# db: make's database of bin/scrotwmd/Makefile, nothing built.
db() {
	make -C "$ROOT/bin/scrotwmd" -pqn BUILDDIR="$W/b" swm-agent-deps-none \
	    2> /dev/null
}

# prereqs TARGET: every prerequisite TARGET's rules name in the database.
prereqs() {
	awk -v t="$1:" '$1 == t { for (i = 2; i <= NF; i++) print $i }' \
	    "$W/db"
}

db > "$W/db"
objs=$( { prereqs "$A/scrotwmd.full"; prereqs "$A/swm-screen.full"; } |
    grep "^$A/obj/.*\.o\$" | sort -u)
if prereqs "$A/swm-screen.full" | grep -qx "$A/obj/screen.o" &&
    prereqs "$A/scrotwmd.full" | grep -qx "$A/obj/main.o"; then
	pass "the agents' objects read from make's database"
else
	fail "make's database names no agent object of scrotwmd or swm-screen"
fi

# A dependency file for each object, naming the probe header, as -MMD
# writes one.
for o in $objs; do
	mkdir -p "$(dirname "$o")"
	printf '%s: %s\n' "$o" "$HDR" > "${o%.o}.d"
done
db > "$W/db"

nod= nostamp=
for o in $objs; do
	p=$(prereqs "$o")
	printf '%s\n' "$p" | grep -qxF "$HDR" || nod="$nod ${o##*/}"
	printf '%s\n' "$p" | grep -qxF "$STAMP" || nostamp="$nostamp ${o##*/}"
done
if [ -z "$nod" ]; then
	pass "each agent object's dependency file is read"
else
	fail "a header changed does not build again:$nod"
fi
if [ -z "$nostamp" ]; then
	pass "each agent object is built again on a new dom0 prefix"
else
	fail "the prefix's stamp is no prerequisite of:$nostamp"
fi

tally_done
