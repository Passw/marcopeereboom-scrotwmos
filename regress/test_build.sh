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

# The two build tools' own properties, which nothing else can see.
#
# A signed blob is only worth its digest if identical inputs give
# identical bytes and the config it was built with is the config the
# fragment asked for.  Both were untrue and neither was visible: the
# kernel stamped a clock and a link counter into every build, the
# initramfs list was rewritten on every run so the cpio and vmlinux
# were rebuilt out of unchanged inputs, and two hardening lines in
# the fragment were silently ignored by kconfig.  The agent had its
# own: the split that makes the stripped agent and its symbols was
# keyed on whether the link's bytes changed, so a rebuild that
# reproduced the same bytes skipped the split and left no agent at all.
# And the agent shipped could be another tree's, built in the same
# musl root, or one linked before the root's prefix was built again.
#
# These cases hold the fixes.  The kernel ones reuse the tree that is
# already built -- they measure `make kernel` on it, they do not
# build one from scratch.  The last hold the Mesa for a guest: the
# checks of what each static binary links, each refusing a binary
# built to break it; libvdrm with no device file; the bounds on the
# agent's and the guest-std blob's sizes; and the glibc root the
# guest's Mesa is built in, its manifest, when it is made again from
# empty, and the build roots made again from their caches.  Between
# them, the VMs' images: their index lines, the screen VM's config and
# initramfs, and the package's blobs.
#
# usage: sh test_build.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KDIR="$ROOT/kernel"
OUT="$ROOT/build/kernel"
AOUT="$ROOT/build/agent"

. "$ROOT/regress/tally.sh"
PLAN=102
# The kernel key the makes below sign with: the caller's RELEASE_KEY, the
# TEST kernel key when none is given, as a check goal's (KERNEL_KEY_DEFAULT,
# lib/libkeys/release.mk); the stub's and swmtool's keys stay the caller's.
export KERNEL_KEY_DEFAULT=test

ARCH=$(uname -m)
[ "$ARCH" = "x86_64" ] || skip "the guest blob is x86_64 only (this is $ARCH)"
# The version comes from the index, not from a literal typed here:
# a kernel bump would otherwise leave every path below pointing at a
# tree that is not there, and a touch of a missing file is silent.
_ver=$(awk '$1 == "guest-std" { print $2 }' "$OUT/index" 2> /dev/null)
[ -n "$_ver" ] || skip "no guest-std entry in $OUT/index (build: make kernel)"
BLOB="$OUT/Image-guest-std-$_ver"
OBJ="$OUT/obj/guest-std"
[ -f "$BLOB" ] || skip "no blob at $BLOB (build: make kernel)"
[ -x "$AOUT/scrotwmd" ] || skip "no agent (build: make agent)"

# A variable of the Makefile, as make gives it.
mkvar() {
	printf 'swm-var:\n\t@echo $(%s)\n' "$1" |
	    (cd "$ROOT" && make -s -f Makefile -f - swm-var) 2> /dev/null
}

# Physical: the top Makefile names the second tree's directory in the root
# by its path as getcwd() gives it, with no link in it.
WORK=$(cd "$(mktemp -d "${TMPDIR:-/tmp}/swmbuild.XXXXXX")" && pwd -P)
[ -n "$WORK" ] || { echo "test_build: no work directory" >&2; exit 1; }
GBIND=
T2=
# A copy of our own, pointed at with KERNEL_FRAGMENT.  Editing the
# tree's fragment races another run and outlives a killed one.
FRAG="$WORK/guest-std.fragment"
cp -p "$KDIR/guest-std.fragment" "$FRAG"
cp -p "$FRAG" "$WORK/fragment.orig"
export KERNEL_FRAGMENT="$FRAG"
cleanup() {
	# A second signal ends what cleanup runs, never cleanup: the signal
	# trap's exit would end the shell here.  Caught, not ignored, so the
	# commands below still take a signal.
	trap : INT TERM HUP
	# The fragment this suite edits is its own copy, so the tree
	# needs nothing put back.  This suite remakes the agent on purpose, which leaves it newer
	# than the blob that carries it — exactly what those guards are
	# for.  Put the artifacts back in order before anything else
	# reads them; with the agent unchanged this is a no-op build.
	(cd "$ROOT" && make kernel) > "$WORK/settle.log" 2>&1 ||
	    cat "$WORK/settle.log" >&2
	[ -z "$GBIND" ] || sudo -n umount "$GBIND"
	# The second tree's directory in the root (its agent's case), and
	# the one it is in, if empty.
	[ -z "$T2" ] || { sudo -n rm -rf --one-file-system \
	    "$MROOT/muslbuild/tree$WORK"; sudo -n rmdir \
	    "$MROOT/muslbuild/tree${WORK%/*}" 2> /dev/null || :; }
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# The byol tree finds each file by its name's line in the kernel index
# (mk/byol-tree.mk, index_file).  A name past the first line is found
# too, and as one word, which the tree's check of each name reads.
mkdir -p "$WORK/kidx/kernel"
printf '%s\n' 'a 1 0 Image-a' 'b 1 0 Image-b' 'c 1 0 Image-c' \
    > "$WORK/kidx/kernel/index"
_f=$(printf 'swm-var:\n\t@echo "[c:$(call byol_file,%s,c)]"\n' \
    "$WORK/kidx" | (cd "$ROOT" && make -s -f mk/byol-tree.mk -f - swm-var) \
    2> /dev/null)
if [ "$_f" = "[c:Image-c]" ]; then
	pass "the byol tree finds a name past the index's first line, one word"
else
	echo "    byol_file gave '$_f'"
	fail "the byol tree's index lookup is not one word"
fi

# ── The blob is a function of its inputs ────────────────────────────

# Nothing changed, so nothing may change: the initramfs list and the
# local fragment are prerequisites of the cpio, and rewriting either
# on every run rebuilt the cpio, relinked vmlinux and made a new blob
# and a new signature out of the same sources.  The first make kernel
# is the test's own: the blob on disk may predate a source change (a
# relinked agent is a changed input), and that rebuild is correct.
_first=0
(cd "$ROOT" && make kernel) > "$WORK/first.log" 2>&1 || _first=1
_d1=$(sha256sum "$BLOB" | cut -d' ' -f1)
if [ "$_first" -ne 0 ]; then
	tail -3 "$WORK/first.log" | sed 's/^/    /'
	fail "the first make kernel failed"
elif (cd "$ROOT" && make kernel) > "$WORK/again.log" 2>&1; then
	_d2=$(sha256sum "$BLOB" | cut -d' ' -f1)
	if [ "$_d1" = "$_d2" ]; then
		pass "a second make kernel leaves the blob byte-identical"
	else
		echo "    $_d1 -> $_d2" | sed 's/^/    /'
		fail "make kernel rebuilt the blob from unchanged inputs"
	fi
else
	tail -3 "$WORK/again.log" | sed 's/^/    /'
	fail "the second make kernel failed"
fi

# And when a relink really is forced, the bytes still land the same:
# without KBUILD_BUILD_TIMESTAMP and KBUILD_BUILD_VERSION the kernel
# stamps the wall clock and an incrementing link counter into
# UTS_VERSION, so no two builds of one commit ever agree.  The relink is
# forced in this tree's own objects: init/version.o gone, and the image
# with it, so make kernel runs kbuild, which builds it again and links.  The source is KCACHE's, every checkout's: not touched.
relink() {
	[ -f "${OBJ:?}/init/version.o" ] &&
	    rm -f -- "${OBJ:?}/init/version.o" \
	    "${OBJ:?}/arch/x86/boot/bzImage"
}
_touched=0
relink && _touched=1
if [ "$_touched" -eq 1 ] &&
    (cd "$ROOT" && make kernel) > "$WORK/relink1.log" 2>&1; then
	_d3=$(sha256sum "$BLOB" | cut -d' ' -f1)
	relink || _touched=0
	if [ "$_touched" -eq 1 ] &&
	    (cd "$ROOT" && make kernel) > "$WORK/relink2.log" 2>&1; then
		_d4=$(sha256sum "$BLOB" | cut -d' ' -f1)
		if [ "$_d3" = "$_d4" ]; then
			pass "two forced relinks of one tree give the same blob"
		else
			echo "    $_d3 -> $_d4" | sed 's/^/    /'
			fail "the blob carries a clock or a link counter"
		fi
	else
		tail -3 "$WORK/relink2.log" | sed 's/^/    /'
		fail "the second forced relink failed"
	fi
else
	tail -3 "$WORK/relink1.log" | sed 's/^/    /'
	fail "the first forced relink failed"
fi

# ── The config is the config the fragment asked for ─────────────────

# merge_config.sh -m returns before its own "did it take" pass and
# olddefconfig drops a symbol with no prompt or an unmet dependency
# without a word, so a hardening line can be ignored.  A line that
# does not take must stop the build.
# MUTEX_SPIN_ON_OWNER has no prompt and is forced on by what selects
# it, so kconfig ignores the line entirely, without turning anything
# off.
printf '%s\n' '# CONFIG_MUTEX_SPIN_ON_OWNER is not set' >> "$FRAG"
if (cd "$ROOT" && make kernel) > "$WORK/drift.log" 2>&1; then
	fail "a fragment line that did not take still built a blob"
elif grep -q "'# CONFIG_MUTEX_SPIN_ON_OWNER is not set' did not take" "$WORK/drift.log"; then
	pass "a fragment line that kconfig ignores stops the build, by name"
else
	tail -3 "$WORK/drift.log" | sed 's/^/    /'
	fail "the build failed for some other reason"
fi
cp "$WORK/fragment.orig" "$FRAG"

# An absent symbol is as off as one written off: kconfig writes no
# line at all for a symbol whose dependencies are unmet, and the
# check must not read that as drift.
printf '%s\n' '# CONFIG_SUNRPC_DEBUG is not set' >> "$FRAG"
if (cd "$ROOT" && make kernel) > "$WORK/absent.log" 2>&1; then
	pass "a symbol absent from .config satisfies 'is not set'"
else
	grep 'did not take' "$WORK/absent.log" | sed 's/^/    /'
	fail "an absent symbol was read as drift"
fi
cp "$WORK/fragment.orig" "$FRAG"

# The two the fragment names that kconfig used to ignore: io_uring had
# no prompt without EXPERT, and debugfs was selected back in by the
# block tracer.  Read them off the config the blob was built with.
# The positive first: two greps that find nothing are also two greps
# on a file that is not there, and "off" must not mean "unreadable".
_cfg="$OUT/obj/guest-std/.config"
if grep -q '^CONFIG_' "$_cfg" 2> /dev/null &&
    ! grep -q '^CONFIG_IO_URING=y' "$_cfg" &&
    ! grep -q '^CONFIG_DEBUG_FS=y' "$_cfg"; then
	pass "io_uring and debugfs are off in the config the blob was built with"
else
	grep -E '^CONFIG_(IO_URING|DEBUG_FS)=y' "$_cfg" 2> /dev/null |
	    sed 's/^/    /'
	fail "a hardening line the fragment states is not in the config, or the config is unreadable"
fi

# The balloon's two lines: the guest side of free page reporting.
# If a rebuild dropped them the device would sit unbound and the VMM's
# RSS would ratchet again, silently -- so pin them present here.
if grep -q '^CONFIG_VIRTIO_BALLOON=y' "$_cfg" 2> /dev/null &&
    grep -q '^CONFIG_PAGE_REPORTING=y' "$_cfg"; then
	pass "the balloon and free page reporting are on in the built config"
else
	fail "the fragment's balloon lines are not in the config the blob was built with"
fi

# W^X is required, so the auditor that checks it must be compiled in: the
# fragment pins CONFIG_DEBUG_WX=y, and test_kernel.sh asserts the boot
# verdict is clean.  If the auditor is not in the config that runtime
# check is vacuous, so pin its presence here.  The '^CONFIG_' positive
# also proves the config is readable, so a missing symbol below is "off",
# not "unreadable".
if grep -q '^CONFIG_' "$_cfg" 2> /dev/null &&
    grep -q '^CONFIG_DEBUG_WX=y' "$_cfg"; then
	pass "the W^X auditor (DEBUG_WX) is in the config the blob was built with"
else
	fail "DEBUG_WX is not in the built config; the boot W^X check is vacuous"
fi

# kprobes (with OPTPROBES) and ftrace are a runtime executable-trampoline
# allocator and a kernel hooking framework -- attack surface with no use
# in a short-lived single-job guest.  The fragment turns them off; pin
# them off in the config the blob was built with, so a selector cannot
# bring either back unnoticed.
if grep -q '^CONFIG_' "$_cfg" 2> /dev/null &&
    ! grep -q '^CONFIG_KPROBES=y' "$_cfg" &&
    ! grep -q '^CONFIG_FTRACE=y' "$_cfg"; then
	pass "kprobes and ftrace are compiled out of the built config"
else
	grep -E '^CONFIG_(KPROBES|FTRACE)=y' "$_cfg" 2> /dev/null | sed 's/^/    /'
	fail "a kprobes/ftrace attack-surface symbol is on in the built config"
fi

# ── The agent survives its own split ────────────────────────────────

# The split was keyed on whether the link's bytes changed against a
# record of the last link.  This toolchain is byte-deterministic, so a
# rebuild reproduces the same bytes: with the products gone -- which
# is what the stale wipe does -- the split was skipped and the run
# ended 0 with no agent at all.  The products are the thing to judge.
rm -f "$AOUT/scrotwmd" "$AOUT/scrotwmd.debug"
if (cd "$ROOT" && make agent) > "$WORK/agent.log" 2>&1; then
	if [ -s "$AOUT/scrotwmd" ] && [ -s "$AOUT/scrotwmd.debug" ]; then
		pass "make agent remakes the agent when only the products are gone"
	else
		tail -3 "$WORK/agent.log" | sed 's/^/    /'
		fail "make agent reported success and left no agent"
	fi
else
	tail -3 "$WORK/agent.log" | sed 's/^/    /'
	fail "make agent failed"
fi

# The stripped agent must be newer than the link it came from (in the
# musl root), or the stale guard in check-kernel reads it as older than
# its sources and skips for good after the rebuild it asked for.
MROOT=${MUSLROOT:-$HOME/musl-dev}
MTREE=$MROOT/muslbuild/tree$(cd "$ROOT" && pwd -P)
AFULL=$MTREE/agent/scrotwmd.full
if [ ! -s "$AFULL" ]; then
	fail "no agent link in the musl root: $AFULL"
elif [ ! "$AFULL" -nt "$AOUT/scrotwmd" ]; then
	pass "the stripped agent is no older than the link it came from"
else
	ls -l --time-style=+%T "$AFULL" "$AOUT/scrotwmd" | sed 's/^/    /'
	fail "the agent is older than its own link"
fi

# The prefix built or installed again links the agent again.  Its
# archives keep the times of their build (meson's install copies them),
# older than an agent linked before the install, so the link takes the
# prefix's stamp, the prefix build's last act.  The stamp is the tree's
# own prefix's: moved, it would build the tree's prefix again, and
# written where it is missing, it would call a prefix built that is not.
# So it is only read, and this tree's agent, its objects and its link,
# all in this tree's directory, are put a second before it, as a prefix
# built after them leaves them.
MDONE=$(mkvar MUSL_PREFIX_DONE)
_done=$(stat -c %Y "$MDONE" 2> /dev/null)
if [ -z "$_done" ]; then
	fail "no prefix stamp in the musl root: $MDONE"
elif ! sudo -n find "$MTREE/agent" -maxdepth 2 -type f \
    \( -name '*.o' -o -name scrotwmd.full \) \
    -exec touch -d "@$((_done - 1))" {} + 2> /dev/null; then
	fail "this tree's agent could not be put before the prefix's stamp"
elif ! (cd "$ROOT" && make agent) > "$WORK/prefix.log" 2>&1; then
	tail -3 "$WORK/prefix.log" | sed 's/^/    /'
	fail "make agent failed with the prefix newer than the agent"
elif [ "$AFULL" -nt "$MDONE" ] && [ ! "$AFULL" -nt "$AOUT/scrotwmd" ] &&
    [ "$(stat -c %Y "$MDONE")" = "$_done" ]; then
	pass "a prefix built again links the agent again, and it is taken"
else
	ls -l --time-style=+%T.%N "$MDONE" "$AFULL" "$AOUT/scrotwmd" |
	    sed 's/^/    /'
	fail "the prefix is newer than the agent and it was not linked again"
fi

# A library's stamp stands only while what it installed is in the prefix.
# A prefix of this case's own: one library whose files are all there,
# by a link too, one whose archive is gone, one built before the lists,
# and one not built; the second and third alone build again.
PG=$WORK/gone
mkdir -p "$PG/prefix/bin" "$PG/prefix/lib"
: > "$PG/prefix/bin/tool"
ln -s tool "$PG/prefix/bin/tool-link"
: > "$PG/prefix/lib/libkept.a"
printf '%s\n' bin/tool bin/tool-link lib/libkept.a > "$PG/kept.files"
printf '%s\n' lib/libgone.a > "$PG/gone.files"
: > "$PG/kept.stamp"
: > "$PG/gone.stamp"
: > "$PG/old.stamp"
_gone=$(make -s --no-print-directory -f "$ROOT/mk/prefix.mk" prefix-gone \
    OUT="$PG" NAMES="kept gone old none" 2> "$WORK/gone.err" | tr '\n' ' ')
if [ "$_gone" = "gone old " ] &&
    grep -q 'gone: 1 of the files .*(lib/libgone.a first)' "$WORK/gone.err"
then
	pass "a library whose files left the prefix builds again"
else
	echo "    named: $_gone" && sed 's/^/    /' "$WORK/gone.err"
	fail "prefix_gone did not name the libraries whose files left"
fi

# Two trees in one root: each builds in a directory of its own there,
# its prefix too, and neither links, takes or removes the other's.  The
# second tree's prefix is named in its own directory, as this tree's is
# in this one's.  A second tree, a copy of this one whose agent carries
# a mark, builds its agent: this tree's prefix stamp and link are the
# same files after, and this tree's agent has no mark.  Its prefix
# would be hours of Mesa, so its make is given this tree's, MUSL_PBD on
# its command line, the same pins and patches, which it then only
# reads.  Its make is given its own BUILDDIR too: run under
# check-build, this tree's rides in MAKEFLAGS, and the second tree's
# agent would be stripped into this tree's build/agent.
T2=$WORK/tree2
MARK=swm-second-tree-$$
_t2full=$MROOT/muslbuild/tree$T2/agent/scrotwmd.full
_sum=$(sha256sum < "$AFULL" 2> /dev/null)
_was=$(stat -c %Y.%y "$AFULL" 2> /dev/null)
_mpfx=$(mkvar MUSLPREFIX)
_mdone=$(stat -c %Y.%y "$MDONE" 2> /dev/null)
mkdir -p "$T2" && (cd "$ROOT" && tar cf - --exclude=./build \
    --exclude=./.git .) | (cd "$T2" && tar xf -) &&
    printf '__asm__(".section .comment\\n.string \\"%s\\"\\n.previous");\n' \
    "$MARK" >> "$T2/bin/scrotwmd/main.c"
T2_OK=$?
_t2pfx=$(printf 'swm-var:\n\t@echo $(MUSLPREFIX)\n' |
    (cd "$T2" && make -s -f Makefile -f - swm-var) 2> /dev/null)
if [ "$_t2pfx" = "$MROOT/muslbuild/tree$T2/prefix/dom0" ] &&
    [ "$_mpfx" = "$MTREE/prefix/dom0" ]; then
	pass "each tree's prefix is in its own directory in the root"
else
	echo "    this tree's: $_mpfx; the second's: $_t2pfx"
	fail "a tree's prefix is not in its own directory"
fi
if [ "$T2_OK" -ne 0 ]; then
	fail "the second tree could not be made"
elif ! (cd "$T2" && make BUILDDIR="$T2/build" \
    MUSL_PBD="$(mkvar MUSL_PBD)" agent) > "$WORK/tree2.log" 2>&1; then
	tail -3 "$WORK/tree2.log" | sed 's/^/    /'
	fail "the second tree's make agent failed"
elif ! grep -qaF "$MARK" "$_t2full"; then
	fail "the second tree's agent is not in its own directory: $_t2full"
elif [ "$(sha256sum < "$AFULL")" = "$_sum" ] &&
    [ "$(stat -c %Y.%y "$AFULL")" = "$_was" ]; then
	pass "a second tree's agent leaves this tree's link as it was"
else
	fail "a second tree's agent build changed this tree's link"
fi
if [ "$T2_OK" -eq 0 ] &&
    [ "$(stat -c %Y.%y "$MDONE" 2> /dev/null)" = "$_mdone" ]; then
	pass "a second tree's build leaves this tree's prefix"
else
	fail "a second tree's build touched this tree's prefix"
fi
if [ "$T2_OK" -ne 0 ]; then
	fail "no second tree: its agent cannot be told apart"
elif ! (cd "$ROOT" && make agent) > "$WORK/tree1.log" 2>&1; then
	tail -3 "$WORK/tree1.log" | sed 's/^/    /'
	fail "make agent failed after the second tree's"
elif ! grep -qaF "$MARK" "$AOUT/scrotwmd" &&
    ! grep -qaF "$MARK" "$AFULL" &&
    grep -qaF "$MARK" "$T2/build/agent/scrotwmd"; then
	pass "this tree's agent is its own, not the second tree's"
else
	fail "this tree took the second tree's agent"
fi

# ── The swmtool the build ships ──────────────────────────────────────

# One static binary, the media's and the release's (make swmtool-static,
# in the musl root): no interpreter and no DT_NEEDED; it runs from a
# root that holds it alone and /dev/null, no loader and no library; and the
# plan suite passes on it, the byol password's $6$ hash musl's crypt(3).
# Its device table is the host kernel's build, which it must have.
STOOL=$(mkvar SWMTOOL_STATIC)
if [ ! -s "$OUT/obj/host/modules.builtin.modinfo" ]; then
	skip_note "no host kernel build for swmtool's table (make kernel-host)" 4
elif ! (cd "$ROOT" && make RELEASE_KEY=test swmtool-static) \
    > "$WORK/stool.log" 2>&1 || [ ! -x "$STOOL" ]; then
	tail -3 "$WORK/stool.log" | sed 's/^/    /'
	fail "make swmtool-static failed"
	skip_note "no static swmtool to read" 3
else
	pass "make swmtool-static makes $STOOL"
	_i=$(readelf -l "$STOOL" 2> /dev/null | grep -c INTERP)
	_n=$(readelf -d "$STOOL" 2> /dev/null | grep -c NEEDED)
	if readelf -h "$STOOL" > /dev/null 2>&1 && [ "$_i" -eq 0 ] &&
	    [ "$_n" -eq 0 ]; then
		pass "swmtool is static: no interpreter, no DT_NEEDED"
	else
		fail "swmtool is not static (INTERP $_i, DT_NEEDED $_n)"
	fi
	# Its one file, and /dev/null, which swmtool opens first: the
	# host's bound in a mount namespace of the run's own (WORK may be
	# nodev), gone with it.
	mkdir -p "$WORK/bare/dev"
	cp "$STOOL" "$WORK/bare/swmtool"
	: > "$WORK/bare/dev/null"
	sudo -n unshare -m sh -c 'mount --bind /dev/null "$1/dev/null" &&
	    exec chroot --userspec="$2" "$1" /swmtool' sh "$WORK/bare" \
	    "$(id -u):$(id -g)" > "$WORK/bare.log" 2>&1
	if [ "$(find "$WORK/bare" -type f -size +0)" = \
	    "$WORK/bare/swmtool" ] &&
	    grep -q '^usage: swmtool <command>' "$WORK/bare.log"; then
		pass "swmtool runs in a root that holds it alone"
	else
		sed 's/^/    /' "$WORK/bare.log"
		fail "swmtool did not run in a root that holds it alone"
	fi
	if sh "$ROOT/regress/test_plan_gen.sh" "$STOOL" \
	    > "$WORK/stool-plan.log" 2>&1; then
		pass "the plan suite passes on the static swmtool"
	else
		grep 'FAIL' "$WORK/stool-plan.log" | sed 's/^/    /'
		fail "the plan suite fails on the static swmtool"
	fi
fi

# ── The Mesa for a guest ──────────

# What each binary links, mk/mesa-links.mk, the check the build
# runs on swm-wl, vmm-gfx and the agent: each refusal on a binary built
# to break it, beside one built to pass, so a refusal is not a check
# that refuses everything.  zink's archive and the Venus driver's are
# small ones of the same shape: zink's names, and the Vulkan dispatch
# tables zink compiles in as every Vulkan driver does; the Venus
# driver's vn_ names.
mkdir -p "$WORK/mesa"
cat > "$WORK/mesa/zink.c" <<-EOF
	const int swm_zink = 1;
	int zink_create_screen(void) { return 0; }
	int vk_instance_dispatch_table_load(void) { return 0; }
EOF
cat > "$WORK/mesa/venus.c" <<-EOF
	int vn_CreateInstance(void) { return 0; }
EOF
_ar=0
for a in zink venus; do
	cc -c -o "$WORK/mesa/$a.o" "$WORK/mesa/$a.c" &&
	    ar rcs "$WORK/mesa/lib$a.a" "$WORK/mesa/$a.o" || _ar=1
done
# links <role> <binary>: the check run alone on it.
links() {
	make -s --no-print-directory -f "$ROOT/mk/mesa-links.mk" \
	    mesa-links-check ROLE="$1" BIN="$WORK/mesa/$2" \
	    ZINK="$WORK/mesa/libzink.a" VENUS="$WORK/mesa/libvenus.a"
}

# mesa_bin <name> <definitions ...>: a binary with main and each name
# defined; "str:text" puts text in its data.
mesa_bin() {
	_n=$1
	shift
	{
		echo 'int main(void) { return 0; }'
		for d in "$@"; do
			case $d in
			str:*)	echo "const char s_$_n[] = \"${d#str:}\";" ;;
			*)	echo "int $d(void) { return 0; }" ;;
			esac
		done
	} > "$WORK/mesa/$_n.c"
	cc -o "$WORK/mesa/$_n" "$WORK/mesa/$_n.c"
}

# links_ok <role> <binary> <what>; links_refused <role> <binary> <words>
# <what>: the check passes, or refuses with words in its line.
links_ok() {
	if links "$1" "$2" > "$WORK/mesa/$2.out" 2>&1; then
		pass "$3"
	else
		sed 's/^/    /' "$WORK/mesa/$2.out"
		fail "$3"
	fi
}
links_refused() {
	if links "$1" "$2" > "$WORK/mesa/$2.out" 2>&1; then
		fail "$4" "the link check passed it"
	elif grep -qF -- "$3" "$WORK/mesa/$2.out"; then
		pass "$4"
	else
		sed 's/^/    /' "$WORK/mesa/$2.out"
		fail "$4" "refused for another reason"
	fi
}

AGENT_DEFS="iris_screen_create zink_create_screen swm_zink swm_vk_proc \
    vk_icdGetInstanceProcAddr vn_CreateInstance"
if [ "$_ar" -ne 0 ]; then
	fail "the archives of the link checks could not be made"
	skip_note "no archives for the link checks" 9
elif ! mesa_bin wl iris_screen_create vk_instance_dispatch_table_load ||
    ! mesa_bin gfx anv_x vk_icdGetInstanceProcAddr \
    vk_instance_dispatch_table_load || ! mesa_bin agent $AGENT_DEFS ||
    ! mesa_bin agent_nozink iris_screen_create swm_vk_proc \
    vk_icdGetInstanceProcAddr vn_CreateInstance ||
    ! mesa_bin agent_anv $AGENT_DEFS anv_x ||
    ! mesa_bin wl_zink iris_screen_create swm_zink ||
    ! mesa_bin gfx_venus anv_x vk_icdGetInstanceProcAddr vn_CreateInstance ||
    ! mesa_bin wl_vpipe iris_screen_create vdrm_vpipe_connect ||
    ! mesa_bin agent_vtest $AGENT_DEFS vn_renderer_create_vtest ||
    ! mesa_bin wl_rdoc iris_screen_create str:librenderdoc.so; then
	fail "the binaries of the link checks could not be built"
	skip_note "no binaries for the link checks" 9
else
	links_ok swm-wl wl "mesa-links: a swm-wl of iris alone passes"
	links_ok vmm-gfx gfx "mesa-links: a vmm-gfx of anv alone passes"
	links_ok scrotwmd agent \
	    "mesa-links: an agent of iris, zink and the Venus driver passes"
	links_refused scrotwmd agent_nozink "has none of zink's archive" \
	    "mesa-links: an agent without zink is refused"
	links_refused scrotwmd agent_anv "has anv in it" \
	    "mesa-links: an agent with anv is refused"
	links_refused swm-wl wl_zink "has zink in it" \
	    "mesa-links: a swm-wl with zink's table is refused"
	links_refused vmm-gfx gfx_venus "has the Venus driver in it" \
	    "mesa-links: a vmm-gfx with the Venus driver is refused"
	links_refused swm-wl wl_vpipe "has vdrm_vpipe_connect" \
	    "mesa-links: a binary with vdrm_vpipe.c is refused"
	links_refused scrotwmd agent_vtest "has vn_renderer_create_vtest" \
	    "mesa-links: a binary with vn_renderer_vtest.c is refused"
	links_refused swm-wl wl_rdoc "names librenderdoc" \
	    "mesa-links: a binary with RenderDoc on is refused"
fi

# libvdrm given no device file, in the static build: no device, and no
# vtest socket touched (regress/test_vdrm.c, built beside the agent).
# Its /tmp is its own, where vtest's socket is.
TVDRM=$MTREE/agent/test_vdrm
if [ ! -x "$TVDRM" ]; then
	fail "no test_vdrm beside the agent: $TVDRM"
elif ! command -v unshare > /dev/null 2>&1 ||
    ! unshare -Urm true 2> /dev/null; then
	skip_note "no user namespace for test_vdrm's own /tmp" 1
elif timeout 10 unshare -Urm sh -c 'mount -t tmpfs none /tmp &&
    exec "$0"' "$TVDRM" > "$WORK/vdrm.out" 2>&1 &&
    grep -qx 'TEST_VDRM device none, socket untouched' "$WORK/vdrm.out"; then
	pass "libvdrm with no device file: none made, no vtest socket touched"
else
	sed 's/^/    /' "$WORK/vdrm.out"
	fail "libvdrm with no device file made one or reached a vtest socket"
fi

# EGL's driver name asked makes no screen (mesa.patch): on virtio-gpu a
# screen is a context of the host's, which the screen VM's vmm-gfx, one
# context, refused at each boot (regress/test_egl_name.c, built beside
# the agent).  On this box's render node; none here, it says so.
TEGL=$MTREE/agent/test_egl_name
if [ ! -x "$TEGL" ]; then
	fail "no test_egl_name beside the agent: $TEGL"
elif timeout 30 "$TEGL" > "$WORK/eglname.out" 2>&1 &&
    grep -qE '^TEST_EGL_NAME [^ ]+ ok$' "$WORK/eglname.out"; then
	pass "EGL's driver name: $(cut -d' ' -f2 "$WORK/eglname.out"), no screen made for it"
elif grep -q '^TEST_EGL_NAME skip: ' "$WORK/eglname.out"; then
	skip_note "EGL's driver name: $(sed 's/^TEST_EGL_NAME skip: //' \
	    "$WORK/eglname.out")" 1
else
	sed 's/^/    /' "$WORK/eglname.out"
	fail "EGL's driver name made a screen, or no name"
fi

# The two size bounds fail the build past them, each as its own rule
# runs it: the stripped agent's, and the guest-std blob's.  A bound of
# 1000 bytes is past every real one.  The agent and the blob are made
# again after, by the same rules, before any other suite reads them.
rm -f "$AOUT/scrotwmd"
if (cd "$ROOT" && make agent AGENT_SIZE_MAX=1000) > "$WORK/asize.log" 2>&1; then
	fail "an agent past AGENT_SIZE_MAX was made"
elif grep -q 'more than 1000 (AGENT_SIZE_MAX)' "$WORK/asize.log" &&
    [ ! -e "$AOUT/scrotwmd" ]; then
	pass "an agent past AGENT_SIZE_MAX fails its rule and is not left"
else
	tail -3 "$WORK/asize.log" | sed 's/^/    /'
	fail "the agent's rule failed for another reason, or left the agent"
fi
if (cd "$ROOT" && make agent) > "$WORK/aback.log" 2>&1; then
	pass "the agent is made again after the AGENT_SIZE_MAX case"
else
	tail -3 "$WORK/aback.log" | sed 's/^/    /'
	fail "the agent was not made again after the AGENT_SIZE_MAX case"
fi
touch "$BLOB"
if (cd "$ROOT" && make "$OUT/.indexed-guest-std" GUEST_STD_MAX=1000) \
    > "$WORK/ksize.log" 2>&1; then
	fail "a guest-std blob past GUEST_STD_MAX was indexed"
elif grep -q 'guest-std is [0-9]* bytes, more than 1000 (GUEST_STD_MAX)' \
    "$WORK/ksize.log"; then
	pass "a guest-std blob past GUEST_STD_MAX fails before its index line"
else
	tail -3 "$WORK/ksize.log" | sed 's/^/    /'
	fail "make kernel failed for another reason"
fi
if (cd "$ROOT" && make kernel) > "$WORK/kback.log" 2>&1 &&
    [ "$OUT/.indexed-guest-std" -nt "$BLOB" ]; then
	pass "the guest-std blob is signed and indexed again after it"
else
	tail -3 "$WORK/kback.log" | sed 's/^/    /'
	fail "the guest-std blob was not signed and indexed again"
fi

# ── The VMs' images ─────────────────────────────────────────────────

# make kernel's flavors on x86_64: one line each of guest-std, netvm,
# ttvm, the device VM's devvm, the disposables' disposable and
# disposable-nonet, the gfx VM's gfxvm and the screen VM's screen in the
# index.  The index holds lines of others too: the Mesa
# overlay's (nctx-mesa), the GSP firmware's (gpu-fw), each held by its
# own cases, and the host's and the installer's kernels once make
# kernel-host or make install-media ran in the tree: these read the
# eight VM flavors' alone.  The make kernel above has made it.
_k='guest-std|netvm|ttvm|devvm|disposable|disposable-nonet|gfxvm|screen'
if [ "$(awk -v k="^($_k)\$" '$1 ~ k { print $1 }' "$OUT/index" | sort |
    uniq -c | awk '{ printf "%s:%s ", $2, $1 }')" = "devvm:1 \
disposable:1 disposable-nonet:1 gfxvm:1 guest-std:1 netvm:1 screen:1 ttvm:1 " ]
then
	pass "make kernel indexes eight flavors, one line each"
else
	sed 's/^/    /' "$OUT/index"
	fail "the index is not one line each of the eight VM flavors"
fi
# The disposables' images: no modules and no FUSE; the no-network one
# with no IP stack and no NIC, its sockets (AF_UNIX) kept; the other
# with guest-std's network.
_dcfg="$OUT/obj/disposable/.config"
_ncfg="$OUT/obj/disposable-nonet/.config"
_off=$(grep -HE '^CONFIG_(MODULES|FUSE_FS|VIRTIO_FS)=' "$_dcfg" "$_ncfg" \
    2> /dev/null; grep -HE '^CONFIG_(INET|IP_PNP|VIRTIO_NET)=' "$_ncfg" \
    2> /dev/null)
_on=0
for _s in NET UNIX DRM_VIRTIO_GPU VIRTIO_BLK OVERLAY_FS USER_NS; do
	grep -q "^CONFIG_$_s=y" "$_ncfg" 2> /dev/null || _on=1
	grep -q "^CONFIG_$_s=y" "$_dcfg" 2> /dev/null || _on=1
done
for _s in INET IP_PNP VIRTIO_NET; do
	grep -q "^CONFIG_$_s=y" "$_dcfg" 2> /dev/null || _on=1
done
if [ "$_on" -eq 0 ] && [ -z "$_off" ]; then
	pass "the disposables' configs: no modules or FUSE, no IP for none"
else
	echo "$_off" | sed 's/^/    /'
	fail "the disposables' configs are not what their fragments state"
fi
# The screen VM's image: its config
# what kernel/screen.fragment states, virtio-gpu with no KMS beside no
# network, user namespace, /dev/mem or module; its initramfs one file,
# /init, the static swm-screen as the agent build made it.
_scfg="$OUT/obj/screen/.config"
_on=0
for _s in DRM DRM_VIRTIO_GPU VIRTIO_PCI VIRTIO_CONSOLE SYSFS DEVTMPFS_MOUNT
do
	grep -q "^CONFIG_$_s=y" "$_scfg" 2> /dev/null || _on=1
done
_off=$(grep -E \
    '^CONFIG_(NET|DRM_VIRTIO_GPU_KMS|USER_NS|DEVMEM|MODULES|VIRTIO_BLK)=' \
    "$_scfg" 2> /dev/null)
if [ "$_on" -eq 0 ] && [ -z "$_off" ]; then
	pass "the screen config: what screen.fragment turns off is off"
else
	echo "$_off" | sed 's/^/    /'
	fail "the screen config is not what kernel/screen.fragment states"
fi
mkdir -p "$WORK/screenrd"
_cpio=$OUT/obj/screen/usr/initramfs_data.cpio
_files=$(cpio -it < "$_cpio" 2> /dev/null |
    while read -r _f; do
	[ "$_f" = dev ] || [ "$_f" = proc ] || [ "$_f" = dev/console ] ||
	    printf '%s ' "$_f"
done)
(cd "$WORK/screenrd" && cpio -id init < "$_cpio") 2> /dev/null
if [ "$_files" = "init " ] && [ -f "$WORK/screenrd/init" ] &&
    ! readelf -l "$WORK/screenrd/init" | grep -q INTERP &&
    cmp -s "$WORK/screenrd/init" "$ROOT/build/agent/swm-screen"; then
	pass "the screen initramfs: /init alone, the static swm-screen"
else
	echo "    files: $_files"
	fail "the screen initramfs is not the static swm-screen alone"
fi
# ttvm's image: its config with the
# place's file systems, NFS's and SMB's clients and what it rests on,
# what ttvm.fragment turns off off; its initramfs /init alone, the static
# swm-tt.
_bcfg="$OUT/obj/ttvm/.config"
_on=0
for _s in XFS_FS EXT4_FS BTRFS_FS VIRTIO_BLK VIRTIO_CONSOLE SYSFS \
    DEVTMPFS_MOUNT FILE_LOCKING NFS_FS NFS_V4_2 CIFS VIRTIO_NET IP_PNP; do
	grep -q "^CONFIG_$_s=y" "$_bcfg" 2> /dev/null || _on=1
done
_off=$(grep -E '^CONFIG_(DRM|USER_NS|FUSE_FS|VFAT_FS|EXFAT_FS)=' \
    "$_bcfg" 2> /dev/null)
if [ "$_on" -eq 0 ] && [ -z "$_off" ]; then
	pass "the ttvm config: its file systems on, what it drops off"
else
	echo "$_off" | sed 's/^/    /'
	fail "the ttvm config is not what kernel/ttvm.fragment states"
fi
mkdir -p "$WORK/ttvmrd"
_cpio=$OUT/obj/ttvm/usr/initramfs_data.cpio
_files=$(cpio -it < "$_cpio" 2> /dev/null |
    while read -r _f; do
	[ "$_f" = dev ] || [ "$_f" = proc ] || [ "$_f" = dev/console ] ||
	    printf '%s ' "$_f"
done)
(cd "$WORK/ttvmrd" && cpio -id init < "$_cpio") 2> /dev/null
if [ "$_files" = "init " ] && [ -f "$WORK/ttvmrd/init" ] &&
    ! readelf -l "$WORK/ttvmrd/init" | grep -q INTERP &&
    cmp -s "$WORK/ttvmrd/init" "$ROOT/build/bin/swm-tt/swm-tt"
then
	pass "the ttvm initramfs: /init alone, the static swm-tt"
else
	echo "    files: $_files"
	fail "the ttvm initramfs is not the static swm-tt alone"
fi
_vf=$(mkvar VM_FLAVORS)
if [ "$(printf '%s\n' $_vf | sort | tr '\n' ' ')" = \
    "devvm disposable disposable-nonet gfxvm gpu-fw-ga10x gpu-fw-tu10x guest-std nctx-mesa nctx-mesa-manifest netvm screen ttvm " ]; then
	pass "the release's VM kernels: the eight kernels, nctx-mesa and its manifest, gpu-fw a family"
else
	echo "    $_vf"
	fail "the release's VM kernels are not the eight kernels, nctx-mesa and its manifest, gpu-fw"
fi


# ── The glibc build root ────────

# The root the guest's Mesa is built in: made from MIRROR, as the musl
# root is, its glibc the pin, with libdrm alone from its pin in it.
# Beside the root, outside it, the manifest of the root's packages,
# which must be the package database's own, its sha256 printed when it
# is written, and each manifest written kept by its sha256.  A changed
# package list makes the root again from empty: no file and no package
# of the old root is left, and the old root's manifest and the files of
# its packages, in the cache beside the root, are.  The root is made
# again from that cache alone, to the manifest's bytes, and a cache file
# that is not the manifest's sha256 is refused.  A bind left under the
# root refuses its removal, however MUSLROOT is spelled.  libdrm is
# built again when the root's package database changes; a make with
# neither changed moves no stamp.  The database's change is make's -W,
# which writes nothing in the root.  A pin the mirror does not serve
# fails the root, names what the mirror serves, and leaves the old root
# and no stamp of it.  The musl root has its manifest too, and is made
# again from its own cache.  The first case asks glibc's repository to
# be a mirror's current, not MIRROR: the root keeps what it was made
# from.
GROOT=$MROOT/glibc-root
GPKGS=$MROOT.glibc-pkgs
GDONE=$GROOT/.root-done
GDRM=$(mkvar GLIBC_DRM)
GPFX=$(mkvar GLIBCPREFIX)
mt() {
	stat -c %y "$1" 2> /dev/null
}
GMAN=$(mkvar GLIBC_MANIFEST)
GCACHE=$(mkvar GLIBC_CACHE)
MMAN=$(mkvar MUSL_MANIFEST)
gmake() {
	_log=$1
	shift
	(cd "$ROOT" && make glibc-root "$@") > "$WORK/$_log" 2>&1 || {
		tail -3 "$WORK/$_log" | sed 's/^/    /'
		return 1
	}
}
# The manifest of the root $1 as its package database gives it, made
# here apart from the Makefile's words: each package's pkgver and
# sha256, sorted.
gman() {
	xbps-query -r "$1" -l | awk '{ print $2 }' | LC_ALL=C sort |
	    while read -r _v; do
		printf '%s %s\n' "$_v" \
		    "$(xbps-query -r "$1" -p filename-sha256 "$_v")"
	done
}
# The manifest $2 holds every package of the root $1, each with a
# digest, and is the database's word for word.  It is outside the root,
# and kept by its sha256 beside it.
gman_ok() {
	_n=$(xbps-query -r "$1" -l 2> /dev/null | wc -l)
	_s=$(sha256sum < "$2" 2> /dev/null | cut -c1-64)
	case $2 in
	"$1"/*) return 1 ;;
	esac
	[ "$_n" -gt 0 ] && [ -s "$2" ] &&
	    [ "$(grep -cE '^[^ ]+ [0-9a-f]{64}$' "$2")" -eq "$_n" ] &&
	    gman "$1" | cmp -s - "$2" && cmp -s "$2" "${2}s/$_s"
}
# MIRROR as make has it here, given or the default; and the default,
# MIRROR as a make given none has it.
_mir=$(mkvar MIRROR)
_def=$(printf 'swm-var:\n\t@echo $(MIRROR)\n' | (cd "$ROOT" &&
    env -u MAKEFLAGS -u MFLAGS -u MIRROR make -s -f Makefile -f - swm-var) \
    2> /dev/null)
if ! sudo -n true 2> /dev/null; then
	skip_note "no sudo -n to make the glibc root" 12
elif [ -z "$GMAN" ] || [ -z "$GCACHE" ] || [ -z "$MMAN" ]; then
	fail "the Makefile names no manifest or cache"
	skip_note "no manifest's place for the build roots' cases" 11
elif ! gmake glibc.log; then
	fail "make glibc-root failed"
	skip_note "no glibc root for its stamps' cases" 11
else
	_pin=$(mkvar GLIBC_PIN)
	_ver=$(xbps-query -r "$GROOT" -p pkgver glibc 2> /dev/null)
	_repo=$(xbps-query -r "$GROOT" -p repository glibc 2> /dev/null)
	_stamps=$(cd "$GPFX" 2> /dev/null && echo *.stamp)
	case $_repo in
	http://*/current | https://*/current) _rok=1 ;;
	*) _rok= ;;
	esac
	if [ -n "$_pin" ] && [ "$_ver" = "$_pin" ] && [ -n "$_rok" ] &&
	    [ -e "$GROOT/usr/lib/libc.so.6" ] &&
	    [ "$_stamps" = libdrm.stamp ] &&
	    [ -s "$GPFX/prefix/lib/libdrm.a" ]; then
		pass "make glibc-root: the pinned glibc, libdrm alone in it"
	else
		echo "    glibc '$_ver' from '$_repo', pin '$_pin';" \
		    "stamps '$_stamps'"
		fail "the glibc root is not the pin, or not libdrm alone"
	fi
	if gman_ok "$GROOT" "$GMAN"; then
		pass "the glibc root's manifest: its database's, outside it"
	else
		echo "    $GMAN"
		gman "$GROOT" | diff - "$GMAN" 2>&1 | head -5 | sed 's/^/    /'
		fail "the glibc root's manifest is not its database's, kept"
	fi
	_p0=$(mt "$GPKGS") _r0=$(mt "$GDONE") _d0=$(mt "$GDRM")
	_m0=$(mt "$GMAN")
	if gmake glibc2.log && [ "$(mt "$GPKGS")" = "$_p0" ] &&
	    [ "$(mt "$GDONE")" = "$_r0" ] && [ "$(mt "$GDRM")" = "$_d0" ] &&
	    [ "$(mt "$GMAN")" = "$_m0" ]; then
		pass "a second make glibc-root moves no stamp"
	else
		fail "make glibc-root moved a stamp with nothing changed"
	fi
	_db=$(ls "$GROOT"/var/db/xbps/pkgdb-*.plist 2> /dev/null | head -1)
	if [ -n "$_db" ] && gmake glibc3.log -W "$_db" &&
	    [ "$(mt "$GDRM")" != "$_d0" ] && [ "$(mt "$GMAN")" != "$_m0" ] &&
	    [ "$(mt "$GDONE")" = "$_r0" ] &&
	    [ "$(mt "$GPKGS")" = "$_p0" ] &&
	    grep -qF "glibc-root: manifest $(sha256sum < "$GMAN")" \
	    "$WORK/glibc3.log"; then
		pass "a changed package database builds libdrm again alone"
	else
		fail "a changed package database did not build libdrm alone"
	fi
	# The same packages in another order: the root is made again from
	# empty, so a file left in the old root is gone and every package
	# was installed after the make began; libdrm is built again and the
	# manifest is the new database's.  The old root's manifest is still
	# kept, as it was, and no file of the cache is gone.  Then the list
	# as it was, its every package from the cache, none downloaded.
	# The install dates are to the minute: the make begins in a minute
	# after the old root's newest one, and each package must have a
	# date.
	_list=$(cat "$GPKGS")
	_rev=$(printf '%s\n' $_list | sort -r | tr '\n' ' ')
	_d1=$(mt "$GDRM")
	_ms=$(sha256sum < "$GMAN" | cut -c1-64)
	_mk=$(mt "${GMAN}s/$_ms")
	gdates() {
		xbps-query -r "$GROOT" -l | awk '{ print $2 }' |
		    while read -r _v; do
			xbps-query -r "$GROOT" -p install-date "$_v" |
			    cut -c1-16
		done
	}
	gcache() {
		(cd "$GCACHE" 2> /dev/null && ls) | LC_ALL=C sort
	}
	gcache > "$WORK/cache.before"
	_old=$(gdates | LC_ALL=C sort | tail -1)
	while [ "$(date '+%Y-%m-%d %H:%M')" = "$_old" ]; do
		sleep 5
	done
	sudo -n touch "$GROOT/.old-day"
	_t0=$(date '+%Y-%m-%d %H:%M')
	if [ -z "$_old" ]; then
		fail "the old glibc root's install dates could not be read"
	elif ! gmake glibc4.log GLIBC_PKGS="$_rev"; then
		fail "a changed package list did not make the root"
	elif [ -e "$GROOT/.old-day" ] || [ -e "$GROOT.new" ] ||
	    [ "$(cat "$GPKGS")" = "$_list" ] ||
	    [ "$(mt "$GDONE")" = "$_r0" ] || [ "$(mt "$GDRM")" = "$_d1" ]; then
		fail "a changed package list did not make the root from empty"
	elif _dates=$(gdates); _n=$(xbps-query -r "$GROOT" -l | wc -l)
	    _ok=$(printf '%s\n' "$_dates" |
	    grep -cE '^[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}$')
	    [ "$_n" -eq 0 ] || [ "$_ok" -ne "$_n" ] ||
	    [ -n "$(printf '%s\n' "$_dates" | awk -v t="$_t0" '$0 < t')" ]; then
		fail "a changed package list left a package of the old day"
	elif ! gman_ok "$GROOT" "$GMAN"; then
		fail "the new root's manifest is not its package database's"
	elif [ -z "$_mk" ] || [ "$(mt "${GMAN}s/$_ms")" != "$_mk" ] ||
	    [ "$(sha256sum < "${GMAN}s/$_ms" | cut -c1-64)" != "$_ms" ]; then
		fail "the old root's manifest went with the old root"
	elif [ -n "$(gcache | LC_ALL=C comm -23 "$WORK/cache.before" -)" ]
	then
		fail "a root made again from empty pruned its cache"
	elif ! gmake glibc5.log || [ "$(cat "$GPKGS")" != "$_list" ]; then
		fail "the package list as it was did not make the root again"
	elif ! grep -q '^0 downloaded' "$WORK/glibc5.log"; then
		grep 'downloaded' "$WORK/glibc5.log" | sed 's/^/    /'
		fail "the root made again did not take its cache's files"
	else
		pass "a changed package list: the root from empty, libdrm again"
	fi
	# The root just made from empty is MIRROR's alone: each package's
	# repository is MIRROR, the one repository xbps keeps an index of in
	# it is MIRROR's, and no xbps.d file of the root names another, so
	# no xbps call that forgets -i could reach one.
	_enc=$(printf '%s' "$_mir" | sed 's/[:/.]/_/g')
	_idx=$(cd "$GROOT/var/db/xbps" 2> /dev/null && for _d in *; do
		[ -d "$_d" ] && [ ! -L "$_d" ] && [ "$_d" != keys ] &&
		    echo "$_d"
	done)
	_rep=$(xbps-query -r "$GROOT" -l 2> /dev/null | awk '{ print $2 }' |
	    while read -r _v; do
		xbps-query -r "$GROOT" -p repository "$_v"
	done | LC_ALL=C sort | uniq -c)
	_cnf=$(cat "$GROOT"/etc/xbps.d/* "$GROOT"/usr/share/xbps.d/* \
	    2> /dev/null | sed -n 's/^[[:space:]]*repository[[:space:]]*=//p' |
	    grep -vxF "$_mir")
	_n=$(xbps-query -r "$GROOT" -l 2> /dev/null | wc -l)
	if [ -n "$_mir" ] && [ "$_idx" = "$_enc" ] && [ -z "$_cnf" ] &&
	    [ "$_rep" = "$(printf '%7d %s' "$_n" "$_mir")" ]; then
		pass "the glibc root's repositories: MIRROR's alone"
	else
		echo "    MIRROR '$_mir'; indexes '$_idx'; xbps.d '$_cnf'"
		printf '%s\n' "$_rep" | head -3 | sed 's/^/    /'
		fail "the glibc root holds a repository that is not MIRROR"
	fi
	# A make given no MIRROR, on its command line or in its
	# environment, makes the root from the default: a changed list
	# makes it from empty, each package's repository the default.
	# Only when the run's MIRROR is the default, as the musl root's
	# mirror must be the glibc root's.  The list as it was makes the
	# root again.
	if [ "$_mir" != "$_def" ]; then
		skip_note "MIRROR ($_mir) is not the default ($_def)" 1
	elif ! (cd "$ROOT" && env -u MAKEFLAGS -u MFLAGS -u MIRROR make \
	    glibc-root MUSLROOT="$MROOT" GLIBC_PKGS="$_rev") \
	    > "$WORK/glibc9.log" 2>&1; then
		tail -3 "$WORK/glibc9.log" | sed 's/^/    /'
		fail "a changed package list with no MIRROR given failed"
	elif _n=$(xbps-query -r "$GROOT" -l 2> /dev/null | wc -l)
	    _rep=$(xbps-query -r "$GROOT" -l 2> /dev/null |
	    awk '{ print $2 }' | while read -r _v; do
		xbps-query -r "$GROOT" -p repository "$_v"
	    done | LC_ALL=C sort | uniq -c)
	    [ "$_n" -eq 0 ] || [ "$(cat "$GPKGS")" = "$_list" ] ||
	    [ "$_rep" != "$(printf '%7d %s' "$_n" "$_def")" ]; then
		printf '%s\n' "$_rep" | head -3 | sed 's/^/    /'
		fail "no MIRROR given: the root is not the default mirror's"
	elif ! gmake glibc10.log || [ "$(cat "$GPKGS")" != "$_list" ] ||
	    ! gman_ok "$GROOT" "$GMAN"; then
		fail "the list as it was did not make the root again"
	else
		pass "no MIRROR given: the root is made from the default"
	fi
	# The root made again from its cache alone, no mirror: a manifest
	# that names a digest no file of the cache has is refused, naming
	# the file; the manifest as it is gives the same bytes again.
	# Neither leaves the root's manifest or stamp moved, and the second
	# leaves no glibc-root.again.
	_m1=$(mt "$GMAN") _r1=$(mt "$GDONE")
	awk 'NR == 1 { $2 = substr($2, 1, 63) (substr($2, 64) == "0" ?
	    "1" : "0") } { print }' "$GMAN" > "$WORK/bad.manifest"
	if (cd "$ROOT" && make glibc-root-again \
	    GLIBC_MANIFEST="$WORK/bad.manifest") > "$WORK/again1.log" 2>&1
	then
		fail "a cache file not the manifest's sha256 was taken"
	elif ! grep -q "is not the manifest's sha256" "$WORK/again1.log"; then
		tail -3 "$WORK/again1.log" | sed 's/^/    /'
		fail "a bad digest failed, but not for its digest"
	elif ! (cd "$ROOT" && make glibc-root-again) > "$WORK/again2.log" \
	    2>&1 || ! grep -q "glibc-root: made again from its cache" \
	    "$WORK/again2.log"; then
		tail -3 "$WORK/again2.log" | sed 's/^/    /'
		fail "the glibc root was not made again from its cache"
	elif [ -e "$GROOT.again" ] || [ "$(mt "$GMAN")" != "$_m1" ] ||
	    [ "$(mt "$GDONE")" != "$_r1" ]; then
		fail "making the glibc root again moved the root or left a dir"
	else
		pass "the glibc root made again from its cache, the same bytes"
	fi
	# Each file of the cache is checked with its .sig2 and the host's
	# Void keys only.  A cache of links to the root's, but the first
	# package's .sig2 a good signature of a key the host does not
	# hold, then no .sig2 for it: each is refused, naming the file.
	_v=$(awk 'NR == 1 { print $1 }' "$GMAN")
	_fc=
	_x=$(ls "$GCACHE/$_v".*.xbps 2> /dev/null)
	mkdir "$WORK/cache" && ln -s "$GCACHE"/* "$WORK/cache/" &&
	    rm "$WORK/cache/${_x##*/}.sig2" &&
	    openssl genpkey -algorithm RSA -out "$WORK/foreign.pem" \
	    2> /dev/null && openssl dgst -sha256 -sign "$WORK/foreign.pem" \
	    -out "$WORK/cache/${_x##*/}.sig2" "$_x" 2> /dev/null &&
	    _fc=$WORK/cache
	if [ -z "$_fc" ] || [ -z "$_x" ]; then
		fail "no scratch cache with a foreign .sig2"
	elif (cd "$ROOT" && make glibc-root-again GLIBC_CACHE="$_fc") \
	    > "$WORK/again3.log" 2>&1; then
		fail "a .sig2 of a key the host does not hold was taken"
	elif ! grep -q "sig2 is not a signature of a host's Void key" \
	    "$WORK/again3.log"; then
		tail -3 "$WORK/again3.log" | sed 's/^/    /'
		fail "a foreign .sig2 failed, but not for its signature"
	elif ! rm "$_fc/${_x##*/}.sig2" || (cd "$ROOT" &&
	    make glibc-root-again GLIBC_CACHE="$_fc") \
	    > "$WORK/again4.log" 2>&1; then
		fail "a cache file with no .sig2 was taken"
	elif ! grep -q "xbps has no .sig2" "$WORK/again4.log"; then
		tail -3 "$WORK/again4.log" | sed 's/^/    /'
		fail "a missing .sig2 failed, but not for its .sig2"
	else
		pass "a cache file is checked with the host's Void keys only"
	fi
	# A bind a killed chroot left under the root, with MUSLROOT spelled
	# through a symlink and with a trailing "/": a changed list is
	# refused, naming the bind, and neither the root nor what is bound
	# loses a file.  The bound dir is a scratch dir of this suite's.
	mkdir "$WORK/bound" && echo keep > "$WORK/bound/keep" &&
	    ln -s "$(realpath "$GROOT/..")" "$WORK/mroot" &&
	    sudo -n mount --bind "$WORK/bound" "$GROOT/scrotwmos" &&
	    GBIND=$GROOT/scrotwmos
	if [ -z "$GBIND" ]; then
		fail "no scratch bind under the glibc root"
	else
		gmake glibc8.log MUSLROOT="$WORK/mroot/" GLIBC_PKGS="$_rev"
		_rc=$?
		sudo -n umount "$GBIND" && GBIND=
		_gv=$(xbps-query -r "$GROOT" -p pkgver glibc 2> /dev/null)
		if [ "$_rc" -eq 0 ] || [ -n "$GBIND" ] ||
		    ! grep -q 'scrotwmos is mounted: a build runs' \
		    "$WORK/glibc8.log" ||
		    [ "$(cat "$WORK/bound/keep" 2> /dev/null)" != keep ] ||
		    [ "$_gv" != "$_pin" ]; then
			fail "a bind under a symlinked MUSLROOT/ not refused"
		else
			pass "a bind under the root refuses its removal"
		fi
	fi
	# A build in the root runs as BUILD_UID, never root: the tree
	# bound read-only, the tree's own directory in the root its own.
	_ro=$(cd "$ROOT" && make -s --eval 'rc-probe: ; @$(call \
	    root_chroot,$(GLIBCROOT),id -u; ! touch .rc-probe 2>/dev/null \
	    && touch $(GLIBC_TBD)/.rc-probe && echo ro,$(GLIBC_TBD))' \
	    rc-probe 2> "$WORK/rc-probe.err")
	_rt=$(mkvar GLIBC_TBD)
	if [ "$_ro" = "$(printf '%s\nro' "$(mkvar BUILD_UID)")" ] &&
	    [ ! -e "$ROOT/.rc-probe" ] &&
	    [ "$(sudo -n stat -c %u "$GROOT$_rt/.rc-probe")" = \
	    "$(mkvar BUILD_UID)" ]; then
		pass "a build in the root runs as BUILD_UID, the tree read-only"
	else
		echo "    $_ro" | sed 's/^/    /'
		sed 's/^/    /' "$WORK/rc-probe.err"
		fail "a build in the root runs as root, or writes the tree"
	fi
	sudo -n rm -f "$GROOT$_rt/.rc-probe"
	# A pin no mirror serves: make fails and names the glibc the mirror
	# serves, the root's stamp is gone, the old root is there with glibc
	# the pin and no half-made root beside it; then the pin as it was
	# makes the root again.
	if gmake glibc6.log GLIBC_PIN=glibc-2.41_999 > /dev/null; then
		fail "a glibc pin the mirror does not serve made the root"
	elif ! grep -qF "the mirror serves $_pin, not the pin glibc-2.41_999" \
	    "$WORK/glibc6.log"; then
		tail -3 "$WORK/glibc6.log" | sed 's/^/    /'
		fail "a failed glibc pin did not name what the mirror serves"
	elif [ -e "$GDONE" ] || [ -e "$GROOT.new" ] ||
	    [ "$(xbps-query -r "$GROOT" -p pkgver glibc)" != "$_pin" ]; then
		fail "a failed glibc pin left the root's stamp, or moved glibc"
	elif ! gmake glibc7.log || [ ! -e "$GDONE" ] ||
	    ! gman_ok "$GROOT" "$GMAN"; then
		fail "the pin as it was did not make the glibc root again"
	else
		pass "a glibc pin the mirror does not serve fails the root"
	fi
	# The musl root's manifest, written as the glibc root's, outside
	# it, and the musl root made again from its own cache to its bytes.
	# A MUSLROOT not yet made is not made here: that is the whole
	# toolchain.
	if [ ! -e "$MROOT/.root-done" ]; then
		skip_note "no musl root made at $MROOT" 1
	elif ! (cd "$ROOT" && make musl-root-again) > "$WORK/musl.log" 2>&1
	then
		tail -3 "$WORK/musl.log" | sed 's/^/    /'
		fail "the musl root was not made again from its cache"
	elif ! gman_ok "$MROOT" "$MMAN" || [ -e "$MROOT.again" ]; then
		fail "the musl root's manifest is not its database's, kept"
	else
		pass "the musl root's manifest, and the root again from cache"
	fi
fi

# ── The build roots' one mirror ──────────────────────────────────────

# Each root is from one mirror, the glibc root from the musl root's,
# held by the Makefile on every make (musl-root-mirror,
# glibc-root-mirror).  The musl root as it is, read here apart from the
# Makefile: each package's repository one of MIRROR's two for musl, and
# no xbps.d file in it naming another; the old indexes of a root updated
# in place are not read.  The Makefile's check takes both roots, and
# refuses, on copies of the roots' package databases in this suite's
# directory: a musl root with one package of another mirror, a musl
# root whose xbps.d names another, and a glibc root from another
# mirror than the musl root's; each naming the root and the repository.
# Then -i: an xbps.d file in the musl root names a local repository,
# unsigned, which xbps takes from, holding a package no mirror serves.
# xbps-install installs what a root lacks and leaves what it has, so
# -i matters for a package the list adds: the list naming the decoy,
# the musl root's install names MIRROR's repositories alone and fails,
# not finding it, and the root does not take it.  The list as it was
# makes the root again, one mirror's.
_mrd=$(mkvar MUSL_REPO_DIRS)
_march=$(mkvar MUSL_ARCH)
mrepos() {
	xbps-query -r "$1" -l 2> /dev/null | awk '{ print $2 }' |
	    while read -r _v; do
		xbps-query -r "$1" -p repository "$_v"
	done
}
mcnf() {
	cat "$1"/etc/xbps.d/*.conf "$1"/usr/share/xbps.d/*.conf 2> /dev/null |
	    sed -n 's/^[[:space:]]*repository[[:space:]]*=[[:space:]]*//p'
}
# make $2... with MUSLROOT=$1 and no MIRROR given: the default's.
rmake() {
	_r=$1
	shift
	(cd "$ROOT" && env -u MAKEFLAGS -u MFLAGS -u MIRROR make \
	    MUSLROOT="$_r" "$@") > "$WORK/rm.log" 2>&1
}
# A copy of the root $1's package database in $2, and of its list $3
# in $4, made here, its stamp newer than its list, so no make installs.
rcopy() {
	mkdir -p "$2/var/db/xbps" &&
	    cp "$1"/var/db/xbps/pkgdb-*.plist "$2/var/db/xbps/" &&
	    cp "$3" "$4" && touch "$2/.root-done"
}
if [ ! -e "$MROOT/.root-done" ] || [ ! -e "$GROOT/.root-done" ]; then
	skip_note "no musl and glibc roots made at $MROOT" 6
else
	_n=$(xbps-query -r "$MROOT" -l 2> /dev/null | wc -l)
	_bad=$(mrepos "$MROOT" | awk -v m="$_mir" -v d="$_mrd" '
	    BEGIN { n = split(d, s, " "); for (i = 1; i <= n; i++)
	    ok[m s[i]] } !($0 in ok)')
	_cnt=$(mrepos "$MROOT" | wc -l)
	_cnf=$(mcnf "$MROOT")
	if [ "$_n" -gt 0 ] && [ "$_cnt" -eq "$_n" ] && [ -z "$_bad" ] &&
	    [ -z "$_cnf" ]; then
		pass "the musl root's repositories: MIRROR's alone"
	else
		echo "    MIRROR '$_mir'; $_cnt of $_n; xbps.d '$_cnf'"
		printf '%s\n' "$_bad" | LC_ALL=C sort | uniq -c | head -3 |
		    sed 's/^/    /'
		fail "the musl root holds a repository that is not MIRROR"
	fi
	if rmake "$MROOT" musl-root-mirror glibc-root-mirror &&
	    ! grep -q 'not from one mirror\|make it again' "$WORK/rm.log"
	then
		pass "the Makefile's check takes both roots, one mirror"
	else
		tail -4 "$WORK/rm.log" | sed 's/^/    /'
		fail "the Makefile's check refused roots of one mirror"
	fi
	# The copies: $F the musl root's, its glibc root's in it.
	F=$WORK/froot
	_x=https://example.invalid/current
	if ! rcopy "$MROOT" "$F" "$MROOT.pkgs" "$F.pkgs" ||
	    ! rcopy "$GROOT" "$F/glibc-root" "$GPKGS" "$F.glibc-pkgs"; then
		fail "no copy of the roots' package databases"
		skip_note "no copy of the roots for the refusals" 1
	else
		_db=$(ls "$F"/var/db/xbps/pkgdb-*.plist)
		cp "$_db" "$WORK/pkgdb.musl"
		awk -v m="<string>$_mir/musl</string>" -v x="$_x" '
		    !d && k && index($0, m) { sub(/<string>[^<]*/,
		    "<string>" x "/musl"); d = 1 }
		    { k = $0 ~ /<key>repository<\/key>/ } { print }' \
		    "$WORK/pkgdb.musl" > "$_db"
		touch "$F/.root-done"
		if rmake "$F" musl-root-mirror ||
		    ! grep -qF "$F: its packages are not from one mirror" \
		    "$WORK/rm.log" ||
		    ! grep -qxF "    1 $_x/musl" "$WORK/rm.log"; then
			tail -4 "$WORK/rm.log" | sed 's/^/    /'
			fail "a musl root with another mirror's package taken"
		else
			pass "a musl root with a package of another: refused"
		fi
		cp "$WORK/pkgdb.musl" "$_db"
		mkdir -p "$F/etc/xbps.d"
		printf 'repository = %s/musl\n' "$_x" > "$F/etc/xbps.d/a.conf"
		touch "$F/.root-done"
		_gdb=$(ls "$F"/glibc-root/var/db/xbps/pkgdb-*.plist)
		if rmake "$F" musl-root-mirror ||
		    ! grep -qxF "    1 $_x/musl" "$WORK/rm.log"; then
			tail -4 "$WORK/rm.log" | sed 's/^/    /'
			fail "a musl root whose xbps.d names another taken"
		elif ! rm "$F/etc/xbps.d/a.conf" || ! sed -i \
		    "s|<string>$_mir</string>|<string>$_x</string>|" "$_gdb" ||
		    ! touch "$F/.root-done" "$F/glibc-root/.root-done" ||
		    rmake "$F" glibc-root-mirror ||
		    ! grep -qF "glibc-root: made from $_x, the musl root from" \
		    "$WORK/rm.log" || ! grep -qF \
		    "make glibc-root MIRROR=$_mir" "$WORK/rm.log"; then
			tail -4 "$WORK/rm.log" | sed 's/^/    /'
			fail "a glibc root of another mirror was taken"
		else
			pass "xbps.d of another, glibc root of another: refused"
		fi
	fi
	# -i.  The decoy, swm-decoy, is no package of Void's: a list that
	# names it can only take it from the decoy's repository.  It has no
	# file, and is removed after if a root took it.  Its make says its
	# commands (--no-silent), a caller's -s or not: its install line is
	# read.
	_dp=swm-decoy
	_mp=$(mkvar MUSL_PKGS)
	D=$WORK/decoy
	_xd=$MROOT/usr/share/xbps.d
	_mkd=
	[ -d "$_xd" ] || _mkd=1
	if ! mkdir -p "$D/pkg" "$D/repo" ||
	    ! (cd "$D/repo" && xbps-create -q -A "$_march" -n "$_dp-1.0_1" \
	    -s "test_build's decoy" "$D/pkg") ||
	    ! XBPS_ARCH=$_march xbps-rindex -a "$D/repo"/*.xbps > /dev/null ||
	    ! sudo -n install -d "$_xd" ||
	    ! printf 'repository=%s\n' "$D/repo" |
	    sudo -n tee "$_xd/zz-decoy.conf" > /dev/null; then
		fail "no decoy repository named in the musl root's xbps.d"
	elif [ "$(XBPS_ARCH=$_march xbps-query -r "$MROOT" -R -p pkgver \
	    "$_dp" 2> /dev/null)" != "$_dp-1.0_1" ]; then
		fail "the decoy is not what xbps without -i takes in the root"
	elif (cd "$ROOT" && make --no-silent musl-root MUSLROOT="$MROOT" \
	    MUSL_PKGS="$_mp $_dp") > "$WORK/decoy.log" 2>&1; then
		fail "a musl root whose list names a decoy was made"
	elif ! grep -q 'xbps-install .* -i .* swm-decoy' "$WORK/decoy.log" ||
	    ! grep -q "Package '$_dp' not found" "$WORK/decoy.log" ||
	    xbps-query -r "$MROOT" "$_dp" > /dev/null 2>&1; then
		grep "$_dp" "$WORK/decoy.log" | tail -3 | sed 's/^/    /'
		fail "the musl root's install took the decoy of its xbps.d"
	else
		pass "-i: the musl root's install names MIRROR alone"
	fi
	sudo -n rm -f "$_xd/zz-decoy.conf"
	[ -z "$_mkd" ] || sudo -n rmdir "$_xd"
	! xbps-query -r "$MROOT" "$_dp" > /dev/null 2>&1 ||
	    sudo -n xbps-remove -y -r "$MROOT" "$_dp" > /dev/null 2>&1
	# The list as it was makes the root again.
	if (cd "$ROOT" && make musl-root MUSLROOT="$MROOT") \
	    > "$WORK/decoy2.log" 2>&1 && rmake "$MROOT" musl-root-mirror &&
	    [ "$(cat "$MROOT.pkgs")" = "$(mkvar MUSL_ROOT_PKGS)" ]; then
		pass "the musl root, the decoy gone, is one mirror's again"
	else
		tail -4 "$WORK/decoy2.log" "$WORK/rm.log" | sed 's/^/    /'
		fail "the musl root is not one mirror's after the decoy"
	fi
fi

# ── The CLC tools of the two roots ──────────────────────────────────

# The Makefile's comparison of the two roots' clc-host lines, given
# lines here: the same lines pass; a package of pkgs at another
# revision, the same upstream version, is refused, naming it with both
# pkgvers; a field with no value in one root is refused, naming it,
# though the lines are the same.
clc_cmp() {
	printf 'swm-cs:\n\t@m="%s"; g="%s"; $(CLC_CMP)\n' "$1" "$2" |
	    (cd "$ROOT" && make -s -f Makefile -f - swm-cs) \
	    > "$WORK/cs.log" 2>&1
}
_cl='llvm=22.1.8 spirvtools=2026.3.1'
_cp=llvm22-devel-22.1.8_1,glslang-16.6.0
if clc_cmp "$_cl pkgs=${_cp}_1" "$_cl pkgs=${_cp}_1"; then
	pass "two roots' same CLC tools pass"
else
	sed 's/^/    /' "$WORK/cs.log" | head -4
	fail "two roots' same CLC tools were refused"
fi
if ! clc_cmp "$_cl pkgs=${_cp}_1" "$_cl pkgs=${_cp}_2" &&
    grep -qF "pkgs: the musl root's glslang-16.6.0_1, the glibc root's" \
    "$WORK/cs.log" && grep -qF "root's glslang-16.6.0_2" "$WORK/cs.log"
then
	pass "a CLC package at another revision is refused, named"
else
	sed 's/^/    /' "$WORK/cs.log" | head -4
	fail "a CLC package at another revision was taken, or not named"
fi
if ! clc_cmp "$_cl glslang= pkgs=${_cp}_1" "$_cl glslang= pkgs=${_cp}_1" &&
    grep -qF "glslang: none in the musl root" "$WORK/cs.log"; then
	pass "a CLC tool missing from both roots is refused, named"
else
	sed 's/^/    /' "$WORK/cs.log" | head -4
	fail "a CLC tool missing from both roots was taken, or not named"
fi

# Two lines that differ, the musl root's a package MIRROR does not
# serve and the glibc root's what MIRROR serves for glibc, read here
# from the mirror apart from the Makefile: the advice names the musl
# root as not MIRROR's, and not the glibc root.  With no MIRROR given
# it asks the default mirror and names the musl root as not the
# default's, and, when MIRROR is the default, not the glibc root.
clc_which() {
	printf 'swm-cw:\n\t@m="%s"; g="%s"; $(CLC_CHECK)\n' "$1" "$2" |
	    (cd "$ROOT" && env -u MAKEFLAGS -u MFLAGS -u MIRROR make -s \
	    -f Makefile -f - swm-cw ${3:+MIRROR="$3"}) > "$WORK/cw.log" 2>&1
}
_gs=
for _p in $(mkvar CLC_PKGS); do
	_v=$(XBPS_ARCH=x86_64 xbps-query -i -M --repository="$_mir" -R \
	    -p pkgver "$_p" 2> /dev/null) && [ -n "$_v" ] || { _gs=; break; }
	_gs=$_gs${_gs:+,}$_v
done
_ms=$(printf '%s' "$_gs" | sed 's/_[0-9]*,/_999,/')
if [ -z "$_gs" ] || [ "$_ms" = "$_gs" ]; then
	echo "    MIRROR '$_mir' serves no CLC_PKGS line for glibc"
	fail "no CLC packages read from MIRROR for the advice's case"
elif clc_which "pkgs=$_ms" "pkgs=$_gs" "$_mir" ||
    ! grep -qF "the musl root's CLC packages are not MIRROR's ($_mir:" \
    "$WORK/cw.log" || grep -qF "the glibc root's CLC packages are not" \
    "$WORK/cw.log"; then
	sed 's/^/    /' "$WORK/cw.log" | tail -4
	fail "the CLC advice did not name the root that is not MIRROR's"
elif clc_which "pkgs=$_ms" "pkgs=$_gs" ||
    ! grep -qF "the musl root's CLC packages are not MIRROR's ($_def:" \
    "$WORK/cw.log" || { [ "$_mir" = "$_def" ] && grep -qF \
    "the glibc root's CLC packages are not" "$WORK/cw.log"; }; then
	sed 's/^/    /' "$WORK/cw.log" | tail -4
	fail "the CLC advice with no MIRROR given did not ask the default"
else
	pass "the CLC advice names the root that is not MIRROR's"
fi

# Both roots' pkgs what MIRROR serves for their arches, and the lines
# differing in a tool's field alone (llvm=): the advice names no root.
# When MIRROR serves both arches the same CLC packages, it says the
# packages are the same and the tools differ, never that MIRROR serves
# the arches other packages; when it serves them other packages, it
# says that.  The musl arch's line is read here from MIRROR too.
_msr=
for _p in $(mkvar CLC_PKGS); do
	[ -n "$_gs" ] || break
	_v=$(XBPS_ARCH=$_march xbps-query -i -M $(for _d in $_mrd; do
	    echo --repository="$_mir$_d"; done) -R -p pkgver "$_p" \
	    2> /dev/null) && [ -n "$_v" ] || { _msr=; break; }
	_msr=$_msr${_msr:+,}$_v
done
if [ -z "$_gs" ] || [ -z "$_msr" ]; then
	echo "    MIRROR '$_mir' serves no CLC_PKGS line for an arch"
	fail "no CLC packages read from MIRROR for the tools' case"
elif clc_which "llvm=1 pkgs=$_msr" "llvm=2 pkgs=$_gs" "$_mir" ||
    grep -qF 'are not MIRROR' "$WORK/cw.log" ||
    ! grep -qF "llvm: the musl root's 1, the glibc root's 2" \
    "$WORK/cw.log"; then
	sed 's/^/    /' "$WORK/cw.log" | tail -4
	fail "the CLC advice for a tool's field named a root, or no field"
elif [ "$_msr" = "$_gs" ] && { grep -qF 'other CLC packages' \
    "$WORK/cw.log" || ! grep -qF 'the same for both arches: the tools' \
    "$WORK/cw.log"; }; then
	sed 's/^/    /' "$WORK/cw.log" | tail -4
	fail "the same CLC packages, other tools: the advice blamed MIRROR"
elif [ "$_msr" != "$_gs" ] && ! grep -qF 'other CLC packages' \
    "$WORK/cw.log"; then
	sed 's/^/    /' "$WORK/cw.log" | tail -4
	fail "MIRROR's other CLC packages per arch were not said"
else
	pass "the CLC advice for a tool's field: no root named, the cause"
fi

# ── The overlay ─────────────────

# The guest's native-context Mesa for its programs, built in the glibc
# root: its archive and the manifest of the root that built it, each
# with its line of four words in the signed index, verified as the
# launcher's operator would; a manifest changed after signing refused.
# A second make moves nothing; a build again in the same root gives
# the same bytes.  Its libraries load their libgallium, named its own
# version, from where PID 1 puts it, need of the root the system
# libraries of the tree's list and no more, and give no process
# libdrm's names.  The archive's listing refuses what must never reach
# a guest's initramfs, the build's (-c) and the index's alike.  The
# package carries both, and the dom0 image made from it, which the
# media boots, too.
NVER=$(awk '$1 == "mesa" { print $2 }' "$ROOT/bin/swm-wl/upstream")
NCPIO=nctx-mesa-$NVER.cpio.zst
NMAN=nctx-mesa-$NVER.manifest
NSTAMP=$GPFX/nctx-mesa/.stamp
NIDX=$OUT/.indexed-nctx-mesa
# swmtool kernel-verify, run in the tree as the build runs it.
SWMTOOL=$(mkvar SWMTOOL_BIN)
case $SWMTOOL in /*) ;; *) SWMTOOL=$ROOT/$SWMTOOL ;; esac
kv() {
	(cd "$ROOT" && "$SWMTOOL" kernel-verify "$@")
}
KBH=$ROOT/lib/libsession/kernel_blob.h
KSEC=$(mkvar KERNEL_SEC)
nmake() {
	_log=$1
	shift
	(cd "$ROOT" && make nctx-mesa "$@") > "$WORK/$_log" 2>&1 || {
		tail -3 "$WORK/$_log" | sed 's/^/    /'
		return 1
	}
}
# NUL bytes, $1 of them.
pad() {
	_i=0
	while [ "$_i" -lt "$1" ]; do
		printf '\0'
		_i=$((_i + 1))
	done
}
# One newc entry, as the guest's kernel reads one: the name $1, the
# mode $2 (octal), the data $3 (a file's, or a link's target), the
# device $4 $5.  cpio cannot write a device node a user cannot make.
NINO=1
newc() {
	_ns=$((${#1} + 1))
	_ds=${#3}
	printf '070701%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X' \
	    "$NINO" "$((0$2))" 0 0 1 0 "$_ds" 0 0 "${4:-0}" "${5:-0}" \
	    "$_ns" 0
	NINO=$((NINO + 1))
	printf '%s\0' "$1"
	pad $(((4 - (110 + _ns) % 4) % 4))
	printf '%s' "$3"
	pad $(((4 - _ds % 4) % 4))
}
# An archive begins with the overlay's directory and a file, the
# entries of a case follow, and the trailer ends it: as
# nctx-mesa.cpio.zst would be.
nhead() {
	newc nctx-mesa 040755 ""
	newc nctx-mesa/needed 0100644 "libc.so.6
"
}
ntrail() {
	newc 'TRAILER!!!' 0 ""
}
# The archive $1 refused by swmtool kernel-verify -c for the reason $2.
nrefused() {
	! kv -c "$1" > "$WORK/kvc.log" 2>&1 &&
	    grep -qF "refused: $2" "$WORK/kvc.log"
}

# ── The GSP firmware's archive ──────

# What the listing takes and refuses of a gpu-fw archive, on archives
# built to break it, as the overlay's are: lib, lib/firmware, then all
# under lib/firmware/; a relative link that stays under
# lib/firmware/nvidia/ taken, as linux-firmware's between chips are; an
# entry outside, an init, an absolute link, a link out of
# lib/firmware/nvidia/ (by its name or by where it leads), a setuid bit
# and a total past GPU_FW_MAX each refused; and kernel-verify lists
# the archive its signed gpu-fw line names.
fhead() {
	newc lib 040755 ""
	newc lib/firmware 040755 ""
	newc lib/firmware/nvidia 040755 ""
	newc lib/firmware/nvidia/1.0 040755 ""
	newc lib/firmware/nvidia/1.0/gsp_ga10x.bin 0100644 "GSP"
}
frefused() {
	! kv -c "$1" gpu-fw > "$WORK/kvf.log" 2>&1 &&
	    grep -qF "refused: $2" "$WORK/kvf.log"
}
{ newc gpu-compositor 040755 ""
    newc gpu-compositor/scrotwmd 0100755 "ELF"
    newc gpu-compositor/gpu-probe 0100755 "ELF"
    fhead; newc lib/firmware/nvidia/ad107 040755 ""
    newc lib/firmware/nvidia/ad107/gsp.bin 0120777 "../1.0/gsp_ga10x.bin"
    ntrail; pad 512; } | zstd -q > "$WORK/fok.zst"
if kv -c "$WORK/fok.zst" gpu-fw > /dev/null 2>&1; then
	pass "gpu-fw: the listing takes the compositor, the probe, the" \
	    "firmware and a relative link in it"
else
	fail "gpu-fw: the listing refused a good firmware archive"
fi
{ fhead; newc etc 040755 ""; ntrail; } | zstd -q > "$WORK/fout.zst"
{ fhead; newc lib/firmware/nvidia/init 0100755 "x"; ntrail; } |
    zstd -q > "$WORK/finit.zst"
{ fhead; newc lib/firmware/nvidia/a 0120777 "/etc/passwd"; ntrail; } |
    zstd -q > "$WORK/fabs.zst"
{ fhead; newc lib/firmware/nvidia/b 0120777 "../../../init"; ntrail; } |
    zstd -q > "$WORK/fesc.zst"
{ fhead; newc lib/firmware/c 0120777 "nvidia/1.0"; ntrail; } |
    zstd -q > "$WORK/fdir.zst"
{ fhead; newc lib/firmware/nvidia/su 0104755 "x"; ntrail; } |
    zstd -q > "$WORK/fsuid.zst"
{ newc nctx-mesa 040755 ""; ntrail; } | zstd -q > "$WORK/fnctx.zst"
# The compositor: anything else beside it, it a link, lib a file.
{ newc gpu-compositor 040755 ""; newc gpu-compositor/sh 0100755 "x"
    fhead; ntrail; } | zstd -q > "$WORK/fcx.zst"
{ newc gpu-compositor 040755 ""
    newc gpu-compositor/scrotwmd 0120777 "../lib/firmware"
    fhead; ntrail; } | zstd -q > "$WORK/fcl.zst"
{ newc lib 0100644 "x"; ntrail; } | zstd -q > "$WORK/flib.zst"
# Through a link: a name that runs into one, as the unpacker follows
# it; a target whose text stays inside but whose path passes a link that
# leads elsewhere (c to nvidia/w, then a three levels up from it).
{ fhead; newc lib/firmware/nvidia/l 0120777 "1.0"
    newc lib/firmware/nvidia/l/x.bin 0100644 "x"; ntrail; } |
    zstd -q > "$WORK/fthru.zst"
{ fhead; newc lib/firmware/nvidia/p 040755 ""
    newc lib/firmware/nvidia/p/q 040755 ""
    newc lib/firmware/nvidia/p/q/c 0120777 "../../w"
    newc lib/firmware/nvidia/p/q/a 0120777 "c/../../../x"; ntrail; } |
    zstd -q > "$WORK/fchain.zst"
if frefused "$WORK/fout.zst" "not under lib/firmware/: etc" &&
    frefused "$WORK/finit.zst" "an entry named init" &&
    frefused "$WORK/fabs.zst" "an absolute link" &&
    frefused "$WORK/fesc.zst" "a link out of lib/firmware/nvidia/" &&
    frefused "$WORK/fdir.zst" "a link out of lib/firmware/nvidia/" &&
    frefused "$WORK/fsuid.zst" "setuid or setgid" &&
    frefused "$WORK/fnctx.zst" "not under lib/firmware/: nctx-mesa" &&
    frefused "$WORK/fthru.zst" "a name through a link" &&
    frefused "$WORK/fchain.zst" "a link through a link" &&
    frefused "$WORK/fcx.zst" "not under lib/firmware/: gpu-compositor/sh" &&
    frefused "$WORK/fcl.zst" \
    "a link out of lib/firmware/nvidia/: gpu-compositor/scrotwmd" &&
    frefused "$WORK/flib.zst" "not a directory: lib"
then
	pass "gpu-fw: the listing refuses an entry outside, an init, an" \
	    "absolute link, links out or through links, setuid, the" \
	    "overlay's shape, aught else beside the compositor"
else
	sed 's/^/    /' "$WORK/kvf.log"
	fail "gpu-fw: the listing took an archive it must refuse"
fi
_max=$(sed -n 's/^#define GPU_FW_MAX[[:space:]]*\([0-9]*\)ULL$/\1/p' "$KBH")
mkdir -p "$WORK/fbig/lib/firmware/nvidia" && truncate -s $((_max + 1)) \
    "$WORK/fbig/lib/firmware/nvidia/big" && (cd "$WORK/fbig" &&
    printf 'lib\nlib/firmware\nlib/firmware/nvidia\nlib/firmware/nvidia/big\n' |
    cpio -o -H newc --quiet | zstd -q -T1) > "$WORK/fbig.zst"
if ! kv -c "$WORK/fbig.zst" gpu-fw > "$WORK/kvf.log" 2>&1 &&
    grep -qF "unpacks past $_max bytes" "$WORK/kvf.log"; then
	pass "gpu-fw: the listing refuses a total past GPU_FW_MAX"
else
	fail "gpu-fw: an archive past GPU_FW_MAX was taken"
fi
rm -rf "$WORK/fbig"
if [ ! -f "$KSEC" ]; then
	skip_note "no kernel key at $KSEC to sign an index" 1
elif mkdir "$WORK/fi" && cp "$WORK/finit.zst" "$WORK/fi/gpu-fw-1.0.cpio.zst" &&
    printf 'gpu-fw 1.0 %s gpu-fw-1.0.cpio.zst\n' \
    "$(sha256sum < "$WORK/fi/gpu-fw-1.0.cpio.zst" | cut -c1-64)" \
    > "$WORK/fi/index" && signify -S -s "$KSEC" \
    -m "$WORK/fi/index" -x "$WORK/fi/index.sig" &&
    ! kv gpu-fw "$WORK/fi" > "$WORK/fi.log" 2>&1 &&
    grep -q "refused: an entry named init" "$WORK/fi.log"; then
	pass "gpu-fw: kernel-verify lists the archive its signed line names"
else
	fail "gpu-fw: kernel-verify took a signed archive with an init"
fi
# A line of the index (the Makefile's index_line) moved forward and then
# back to bytes already in it goes on top of its name again, as the first
# line of a name is the one taken; the names in order, so two names
# written in either order make the same index, and the same lines written
# again leave it and its signature.
if [ ! -f "$KSEC" ]; then
	skip_note "no kernel key at $KSEC to sign an index" 1
else
	mkdir "$WORK/il" "$WORK/il2" && echo A > "$WORK/il/a" &&
	    echo B > "$WORK/il/b"
	printf '%s\n' 'il:' \
	    '	$(call index_line,guest-std,6.1,$(KOUT)/a)' \
	    '	$(call index_line,guest-std,6.2,$(KOUT)/b)' \
	    '	$(call index_line,guest-std,6.1,$(KOUT)/a)' \
	    '	$(call index_line,netvm,6.1,$(KOUT)/a)' \
	    '	cp $(KOUT)/index.sig $(KOUT)/sig0' \
	    '	$(call index_line,guest-std,6.1,$(KOUT)/a)' \
	    '	$(call index_line,netvm,6.1,$(KOUT)/a)' \
	    'il2:' \
	    '	$(call index_line,netvm,6.1,$(KOUT)/a)' \
	    '	$(call index_line,guest-std,6.2,$(KOUT)/b)' \
	    '	$(call index_line,guest-std,6.1,$(KOUT)/a)' > "$WORK/il.mk"
	cp "$WORK/il/a" "$WORK/il/b" "$WORK/il2/"
	(cd "$ROOT" &&
	    make -s -f Makefile -f "$WORK/il.mk" KOUT="$WORK/il" il &&
	    make -s -f Makefile -f "$WORK/il.mk" KOUT="$WORK/il2" il2) \
	    > "$WORK/il.log" 2>&1
	_a=$(sha256sum < "$WORK/il/a" | cut -c1-64)
	if [ "$(sed -n 1p "$WORK/il/index")" = "guest-std 6.1 $_a a" ] &&
	    [ "$(sed -n 3p "$WORK/il/index")" = "netvm 6.1 $_a a" ] &&
	    cmp -s "$WORK/il/index" "$WORK/il2/index" &&
	    cmp -s "$WORK/il/sig0" "$WORK/il/index.sig"; then
		pass "an index line moved back goes on top; either order, one index"
	else
		sed 's/^/    /' "$WORK/il/index" "$WORK/il.log" | head -8
		fail "an index line not first of its name, or the order changes the index"
	fi
fi
if ! sudo -n true 2> /dev/null; then
	skip_note "no sudo -n to build the overlay in the glibc root" 25
elif ! nmake nctx1.log; then
	fail "make nctx-mesa failed"
	skip_note "no overlay for its cases" 24
else
	_l=$(grep '^nctx-mesa ' "$OUT/index" | head -1)
	set -- $_l
	if [ $# -eq 4 ] && [ "$2" = "$NVER" ] && [ "$4" = "$NCPIO" ] &&
	    [ "$3" = "$(sha256sum < "$OUT/$NCPIO" | cut -c1-64)" ] &&
	    kv nctx-mesa "$OUT" > /dev/null 2>&1; then
		pass "the nctx-mesa line, four words, verified"
	else
		echo "    $_l"
		fail "the nctx-mesa line is not the archive's, or not verified"
	fi
	_l=$(grep '^nctx-mesa-manifest ' "$OUT/index" | head -1)
	set -- $_l
	if [ $# -eq 4 ] && [ "$2" = "$NVER" ] && [ "$4" = "$NMAN" ] &&
	    cmp -s "$OUT/$NMAN" "$GMAN" &&
	    kv nctx-mesa-manifest "$OUT" > /dev/null 2>&1; then
		pass "the nctx-mesa-manifest line: the glibc root's, verified"
	else
		echo "    $_l"
		fail "the manifest's line is not the root's manifest, verified"
	fi
	mkdir "$WORK/km" && cp "$OUT/index" "$OUT/index.sig" "$OUT/$NMAN" \
	    "$WORK/km/" && echo 'gcc-0.0_1 0000' >> "$WORK/km/$NMAN"
	if ! kv nctx-mesa-manifest "$WORK/km" > "$WORK/km.log" 2>&1 &&
	    grep -qF "hash is not index's" "$WORK/km.log"; then
		pass "a manifest changed after signing is refused"
	else
		fail "a manifest changed after signing was taken"
	fi
	_s0=$(mt "$NSTAMP") _i0=$(mt "$NIDX") _g0=$(mt "$OUT/index.sig")
	if nmake nctx2.log && [ "$(mt "$NSTAMP")" = "$_s0" ] &&
	    [ "$(mt "$NIDX")" = "$_i0" ] &&
	    [ "$(mt "$OUT/index.sig")" = "$_g0" ]; then
		pass "a second make nctx-mesa moves nothing"
	else
		fail "a second make nctx-mesa moved a stamp or the index"
	fi
	# The same root builds it again, from its source (its unpack's
	# cookie gone with its stamp): the same bytes, so the index keeps
	# its lines and is not signed again.
	_d0=$(sha256sum < "$OUT/$NCPIO")
	if sudo -n rm -f "$NSTAMP" "$GPFX/nctx-mesa/.unpacked" &&
	    nmake nctx3.log &&
	    grep -q 'agent: building nctx-mesa' "$WORK/nctx3.log" &&
	    [ "$(sha256sum < "$OUT/$NCPIO")" = "$_d0" ] &&
	    [ "$(mt "$OUT/index.sig")" = "$_g0" ]; then
		pass "two builds in one glibc root give the same bytes"
	else
		echo "    $_d0 -> $(sha256sum < "$OUT/$NCPIO")"
		fail "a second build in one glibc root gave other bytes"
	fi
	# The shader check alone (agent.mk's nctx-shaders), on a copy of
	# the overlay's build.ninja and of what mesa_clc and vtn_bindgen2
	# made: exactly the lines of mesa-shaders.sha256 that
	# nctx-mesa.shaders names.  A build that makes one of them fewer,
	# and a copy of the sum file with one byte of an iris line
	# changed, are refused.
	_nb=$GPFX/nctx-mesa/build
	_sb=$WORK/sb/dom0/nctx-mesa/build
	_spv=src/intel/shaders/intel_gfx125_shaders.spv
	# Each output build.ninja gives the three tools, as the check reads
	# them, is copied, not only the list's: one more is seen here too.
	mkdir -p "$_sb" && cp "$_nb/build.ninja" "$WORK/sb.ninja" &&
	    (cd "$_nb" && awk '/^build /{ b = $0 }
	    /COMMAND = .*(mesa_clc|vtn_bindgen2|glslang)/{
	    sub(/^build /, "", b); sub(/:.*/, "", b); print b }' build.ninja |
	    tr ' ' '\n' | grep . | cpio -pdm --quiet "$_sb")
	nshaders() {
		cp "$2" "$_sb/build.ninja" &&
		    make -s -f "$1/mk/agent.mk" BUILDDIR="$WORK/sb" \
		    ONLY_PINS="libdrm mesa" nctx-shaders > "$WORK/ns.log" 2>&1
	}
	if nshaders "$ROOT" "$WORK/sb.ninja"; then
		pass "the overlay's shaders: the list's lines, exactly"
	else
		sed 's/^/    /' "$WORK/ns.log" | head -6
		fail "the overlay's shaders are not the list's lines"
	fi
	awk -v o="build $_spv:" 'index($0, o) == 1 { s = 1; next }
	    s && /^ / { next } { s = 0; print }' "$WORK/sb.ninja" \
	    > "$WORK/sb1.ninja"
	if ! nshaders "$ROOT" "$WORK/sb1.ninja" &&
	    grep -q "is not the lines of mesa-shaders.sha256" "$WORK/ns.log" &&
	    grep -q "^< .*  $_spv\$" "$WORK/ns.log"; then
		pass "a build that makes one iris shader fewer is refused"
	else
		fail "a build that makes one iris shader fewer was taken"
	fi
	mkdir -p "$WORK/t/mk" "$WORK/t/bin/swm-wl" &&
	    cp "$ROOT/mk/agent.mk" "$ROOT/mk/cc.mk" "$ROOT/mk/jobs.mk" \
	    "$ROOT/mk/prefix.mk" "$ROOT/mk/virgl-audit.keys" "$WORK/t/mk/" &&
	    (cd "$ROOT/bin/swm-wl" && cp upstream mesa.patch \
	    virglrenderer.audit nctx-mesa.shaders "$WORK/t/bin/swm-wl/") &&
	    awk -v p="$_spv" '$2 == p { c = substr($0, 1, 1);
	    $0 = (c == "0" ? "1" : "0") substr($0, 2) } { print }' \
	    "$ROOT/bin/swm-wl/mesa-shaders.sha256" \
	    > "$WORK/t/bin/swm-wl/mesa-shaders.sha256"
	if ! nshaders "$WORK/t" "$WORK/sb.ninja" &&
	    grep -q "is not the lines of mesa-shaders.sha256" "$WORK/ns.log" &&
	    grep -q "^> .*  $_spv\$" "$WORK/ns.log"; then
		pass "one byte of an iris line changed in the sums is refused"
	else
		fail "one byte of an iris line changed in the sums was taken"
	fi
	# Its libraries, read here from the archive apart from the build.
	mkdir "$WORK/x" && (cd "$WORK/x" && zstd -dcq "$OUT/$NCPIO" |
	    cpio -idm --quiet --no-absolute-filenames)
	_libs=$(cd "$WORK/x" && find nctx-mesa/lib -type f | LC_ALL=C sort)
	_g=nctx-mesa/lib/libgallium-$NVER-swm.so
	_bad=
	for _f in $_libs; do
		[ "$(readelf -d "$WORK/x/$_f" | sed -n \
		    's/.*(RUNPATH).*\[\(.*\)\]/\1/p')" = /run/swm/mesa/lib ] ||
		    _bad="$_bad $_f"
	done
	if [ -n "$_libs" ] && [ -z "$_bad" ] && [ -f "$WORK/x/$_g" ] &&
	    readelf -d "$WORK/x/$_g" | grep -q \
	    "(SONAME).*\[libgallium-$NVER-swm.so\]"; then
		pass "each library's DT_RUNPATH, libgallium $NVER-swm"
	else
		echo "    no RUNPATH /run/swm/mesa/lib:$_bad"
		fail "a library's DT_RUNPATH, or libgallium's name, is wrong"
	fi
	(cd "$WORK/x" && for _f in $_libs; do readelf -d "$_f"; done) |
	    awk '/\(SONAME\)/ { gsub(/.*\[|\].*/, ""); own[$0] = 1 }
	    /\(NEEDED\)/ { gsub(/.*\[|\].*/, ""); n[$0] = 1 }
	    END { for (s in n) if (!(s in own)) print s }' |
	    LC_ALL=C sort > "$WORK/needed"
	if cmp -s "$WORK/needed" "$ROOT/bin/swm-wl/nctx-mesa.needed" &&
	    cmp -s "$WORK/needed" "$WORK/x/nctx-mesa/needed" &&
	    cmp -s "$ROOT/bin/swm-wl/nctx-mesa.symvers" \
	    "$WORK/x/nctx-mesa/symvers" &&
	    [ "$(cat "$WORK/x/nctx-mesa/glibc")" = "$(mkvar GLIBC_PIN)" ]; then
		pass "its DT_NEEDED set is nctx-mesa.needed, the archive's"
	else
		diff "$ROOT/bin/swm-wl/nctx-mesa.needed" "$WORK/needed" |
		    head -5 | sed 's/^/    /'
		fail "its DT_NEEDED set, or its lists, are not the tree's"
	fi
	_bad=
	for _f in $_libs; do
		! nm -D --defined-only "$WORK/x/$_f" | awk '{ print $3 }' |
		    grep -q '^drm' || _bad="$_bad $_f"
	done
	if [ -n "$_libs" ] && [ -z "$_bad" ]; then
		pass "no library of it gives a process libdrm's names"
	else
		echo "    $_bad"
		fail "a library of it exports libdrm's names"
	fi
	# What the listing refuses, on archives built to break it.
	{ nhead; newc nctx-mesa/lib 040755 ""
	    newc nctx-mesa/lib/a.so 0100755 "ELF"; ntrail; pad 512; } |
	    zstd -q > "$WORK/ok.zst"
	if kv -c "$WORK/ok.zst" > /dev/null 2>&1; then
		pass "the listing takes files and directories, then zeros"
	else
		fail "the listing refused a good archive"
	fi
	{ nhead; newc etc 040755 ""; newc etc/x 0100644 "x"; ntrail; } |
	    zstd -q > "$WORK/out.zst"
	if nrefused "$WORK/out.zst" "not under nctx-mesa/: etc"; then
		pass "the listing refuses an entry outside nctx-mesa/"
	else
		fail "an entry outside nctx-mesa/ was taken"
	fi
	{ nhead; newc nctx-mesa/init 0100755 "#!/bin/sh"; ntrail; } |
	    zstd -q > "$WORK/init.zst"
	if nrefused "$WORK/init.zst" "an entry named init: nctx-mesa/init"
	then
		pass "the listing refuses an entry named init"
	else
		fail "an entry named init was taken"
	fi
	{ nhead; newc nctx-mesa/mem 020600 "" 1 1; ntrail; } |
	    zstd -q > "$WORK/dev.zst"
	if nrefused "$WORK/dev.zst" "not a file or a directory: c"
	then
		pass "the listing refuses a device node"
	else
		fail "a device node was taken"
	fi
	{ nhead; newc nctx-mesa/fifo 010644 ""; ntrail; } |
	    zstd -q > "$WORK/fifo.zst"
	if nrefused "$WORK/fifo.zst" "not a file or a directory: p"
	then
		pass "the listing refuses a fifo"
	else
		fail "a fifo was taken"
	fi
	{ nhead; newc nctx-mesa/su 0104755 "ELF"; ntrail; } |
	    zstd -q > "$WORK/suid.zst"
	if nrefused "$WORK/suid.zst" "setuid or setgid: nctx-mesa/su"; then
		pass "the listing refuses a setuid bit"
	else
		fail "a setuid file was taken"
	fi
	# No link at all: the kernel unpacks through one a later name
	# runs into, so even one whose target reads as inside would
	# carry an entry out: nctx-mesa itself a link to lib, then a
	# module under it; a chain whose last link is the root; a link
	# to PID 1.
	{ nhead; newc nctx-mesa/l 0120777 "../etc/passwd"; ntrail; } |
	    zstd -q > "$WORK/link.zst"
	{ newc nctx-mesa 0120777 "lib"
	    newc nctx-mesa/modules/evil.ko 0100644 "ELF"; ntrail; } |
	    zstd -q > "$WORK/ltop.zst"
	{ newc nctx-mesa 0120777 "init"; ntrail; } |
	    zstd -q > "$WORK/linit.zst"
	{ nhead; newc nctx-mesa/d 0120777 "."
	    newc nctx-mesa/l1 0120777 "d/d"
	    newc nctx-mesa/l2 0120777 "l1/.."
	    newc nctx-mesa/l2/sbin/x 0100755 "ELF"; ntrail; } |
	    zstd -q > "$WORK/lchain.zst"
	if nrefused "$WORK/link.zst" "not a file or a directory: l" &&
	    nrefused "$WORK/ltop.zst" "not a file or a directory: l" &&
	    nrefused "$WORK/linit.zst" "not a file or a directory: l" &&
	    nrefused "$WORK/lchain.zst" "not a file or a directory: l"
	then
		pass "the listing refuses links, a chain, nctx-mesa as one"
	else
		fail "an archive with a link was taken"
	fi
	# A second archive after the first's trailer, in the same stream:
	# GNU cpio lists the first alone, the kernel unpacks both.
	{ nhead; ntrail; newc init 0100755 "#!/bin/sh"
	    newc lib 040755 ""; newc lib/evil.ko 0100644 "ELF"; ntrail; } |
	    zstd -q > "$WORK/cat.zst"
	if nrefused "$WORK/cat.zst" "bytes past its trailer that are not"
	then
		pass "the listing refuses a second archive after the first"
	else
		fail "a second archive after the first was taken"
	fi
	# The trailer's own data: the kernel reads it as more stream.
	{ nhead; newc 'TRAILER!!!' 0 "070701x"; } | zstd -q > "$WORK/tb.zst"
	if nrefused "$WORK/tb.zst" "bytes past its trailer that are not"
	then
		pass "the listing refuses a trailer with data"
	else
		fail "a trailer with data was taken"
	fi
	# Past the bound unpacked, a sparse file small on disk and in zstd.
	_max=$(($(sed -n 's/^#define NCTX_MESA_MAX[^(]*(\(.*\)ULL\(.*\))$/\1\2/p' \
	    "$KBH")))
	mkdir -p "$WORK/big/nctx-mesa" && truncate -s $((_max + 1)) \
	    "$WORK/big/nctx-mesa/big" && (cd "$WORK/big" &&
	    printf 'nctx-mesa\nnctx-mesa/big\n' | cpio -o -H newc --quiet |
	    zstd -q -T1) > "$WORK/big.zst"
	if ! kv -c "$WORK/big.zst" > "$WORK/kvc.log" 2>&1 &&
	    grep -qF "unpacks past $_max bytes" "$WORK/kvc.log"; then
		pass "the listing refuses a total past NCTX_MESA_MAX"
	else
		fail "an archive past NCTX_MESA_MAX was taken"
	fi
	rm -rf "$WORK/big"
	# The index's check lists the file its line names: an archive with
	# an init, signed into an index of its own with the tree's key.
	{ nhead; newc nctx-mesa/init 0100755 "x"; ntrail; } |
	    zstd -q > "$WORK/kvi.zst"
	if [ ! -f "$KSEC" ]; then
		skip_note "no kernel key at $KSEC to sign an index" 1
	elif mkdir "$WORK/ki" && cp "$WORK/kvi.zst" "$WORK/ki/$NCPIO" &&
	    printf 'nctx-mesa %s %s %s\n' "$NVER" \
	    "$(sha256sum < "$WORK/ki/$NCPIO" | cut -c1-64)" "$NCPIO" \
	    > "$WORK/ki/index" && signify -S -s "$KSEC" \
	    -m "$WORK/ki/index" -x "$WORK/ki/index.sig" &&
	    ! kv nctx-mesa "$WORK/ki" > "$WORK/ki.log" 2>&1 &&
	    grep -q "refused: an entry named init" "$WORK/ki.log"; then
		pass "kernel-verify lists the archive its signed line names"
	else
		fail "kernel-verify took a signed archive with an init"
	fi
	# The package, and the dom0 image the media boots, made from it.
	_pkg=
	if (cd "$ROOT" && make pkg) > "$WORK/pkg.log" 2>&1; then
		_pkg=$(ls "$ROOT"/build/pkg/scrotwmos-*.xbps 2> /dev/null |
		    head -1)
	else
		tail -3 "$WORK/pkg.log" | sed 's/^/    /'
	fi
	# The VM kernels are the world's kernel store's, not the package's:
	# it carries an empty usr/local/build/, the store's mount point.
	# The archive has no entry for a directory; xbps names it in
	# files.plist's dirs, and a file under it would be in files.
	if [ -n "$_pkg" ] && zstd -dcq "$_pkg" | tar -xOf - ./files.plist |
	    grep -qx "[[:space:]]*<string>/usr/local/build</string>" &&
	    ! zstd -dcq "$_pkg" | tar -xOf - ./files.plist |
	    grep -q "<string>/usr/local/build/"; then
		pass "the package carries no VM kernel, an empty build/"
	else
		fail "the package carries a VM kernel, or no build/"
	fi
	# The GSP firmware, made here as nctx-mesa is, for make kernel
	# makes neither: its gpu-fw line verified, its files NVIDIA's at
	# the graft's version.
	_fv=$(cut -d' ' -f1 "$ROOT/kernel/nvidia/upstream")
	_fw=gpu-fw-ga10x-$_fv.cpio.zst
	_fwt=gpu-fw-tu10x-$_fv.cpio.zst
	if ! (cd "$ROOT" && make gpu-fw) > "$WORK/gpufw.log" 2>&1; then
		tail -3 "$WORK/gpufw.log" | sed 's/^/    /'
	fi
	# An archive's firmware files, one a line, in name order.
	_fwf() {
		zstd -dcq "$OUT/$1" | cpio -it --quiet 2> /dev/null |
		    grep "^lib/firmware/nvidia/$_fv/." | LC_ALL=C sort |
		    tr '\n' ' '
	}
	_fd=lib/firmware/nvidia/$_fv
	if kv gpu-fw-ga10x "$OUT" > /dev/null 2>&1 &&
	    kv gpu-fw-tu10x "$OUT" > /dev/null 2>&1 &&
	    [ "$(_fwf "$_fw")" = \
	    "$_fd/gsp_ga10x.bin $_fd/ucodes_ga10x.bin " ] &&
	    [ "$(_fwf "$_fwt")" = \
	    "$_fd/gsp_tu10x.bin $_fd/ucodes_tu10x.bin " ]; then
		pass "gpu-fw: one archive a family, its two files, verified"
	else
		fail "gpu-fw: the family archives do not verify"
	fi
	_img=$OUT/dom0root/usr/local/build
	if [ -n "$_pkg" ] && (cd "$ROOT" && make "$OUT/dom0root.done") \
	    > "$WORK/img.log" 2>&1 && [ -d "$_img" ] &&
	    [ -z "$(ls -A "$_img")" ]; then
		pass "the dom0 image the media boots: build/ empty, the mount point"
	else
		tail -3 "$WORK/img.log" | sed 's/^/    /'
		fail "the dom0 image's build/ is not there, or not empty"
	fi
fi
# The firmware package's allowlist (fw.ok), on packages made here: the
# graft's version, each family's gsp_ and ucodes_ files and nothing
# else, or the build stops and names the files the package holds.
_fv=$(cut -d' ' -f1 "$ROOT/kernel/nvidia/upstream")
# fwpkg <name> <file>...: a package of those files, each a few bytes;
# a file given as name=target is a link to target.
fwpkg() {
	_n=$1
	shift
	rm -rf "$WORK/fwp/$_n"
	_d=$WORK/fwp/$_n/usr/lib/firmware/nvidia/$_fv
	mkdir -p "$_d"
	for _f in "$@"; do
		case $_f in
		*=*)	ln -s "${_f#*=}" "$_d/${_f%%=*}" ;;
		*)	echo "$_f" > "$_d/$_f" ;;
		esac
	done
	tar -C "$WORK/fwp/$_n" -cf - ./usr | zstd -q > "$WORK/fwp/$_n.xbps"
}
# fwok <name>: make fw.ok of that package; its output in fw-<name>.log.
fwok() {
	(cd "$ROOT" && make BUILDDIR="$WORK/fwb-$1" \
	    GPUFW_PKG="$WORK/fwp/$1.xbps" "$WORK/fwb-$1/gpu-fw/fw.ok") \
	    > "$WORK/fw-$1.log" 2>&1
}
_all="gsp_ga10x.bin ucodes_ga10x.bin gsp_tu10x.bin ucodes_tu10x.bin"
fwpkg good $_all
fwpkg extra $_all gsp_log_ga10x.bin
fwpkg missing gsp_ga10x.bin ucodes_ga10x.bin gsp_tu10x.bin
fwpkg link gsp_ga10x.bin ucodes_ga10x.bin gsp_tu10x.bin \
    ucodes_tu10x.bin=gsp_tu10x.bin
if fwok good; then
	pass "gpu-fw: a package of each family's gsp_ and ucodes_ is taken"
else
	tail -3 "$WORK/fw-good.log" | sed 's/^/    /'
	fail "gpu-fw: a package of each family's gsp_ and ucodes_ is refused"
fi
if ! fwok extra && grep -q 'gsp_log_ga10x\.bin' "$WORK/fw-extra.log"; then
	pass "gpu-fw: a package with a file more is refused, the file named"
else
	tail -3 "$WORK/fw-extra.log" | sed 's/^/    /'
	fail "gpu-fw: a package with a file more is taken, or not named"
fi
if ! fwok missing && _got=$(sed -n 's/.* but://p' "$WORK/fw-missing.log") &&
    [ -n "$_got" ] && ! echo "$_got" | grep -q ucodes_tu10x; then
	pass "gpu-fw: a package missing ucodes_tu10x.bin is refused"
else
	tail -3 "$WORK/fw-missing.log" | sed 's/^/    /'
	fail "gpu-fw: a package missing ucodes_tu10x.bin is taken"
fi
if ! fwok link && grep -q './ucodes_tu10x\.bin' "$WORK/fw-link.log"; then
	pass "gpu-fw: a package with a link is refused, the link named"
else
	tail -3 "$WORK/fw-link.log" | sed 's/^/    /'
	fail "gpu-fw: a package with a link is taken, or not named"
fi

tally_done
