#!/bin/sh
# The two build tools' own properties, which nothing else can see.
#
# A signed blob is only worth its digest if identical inputs give
# identical bytes and the config it was built with is the config the
# fragment asked for.  Both were untrue and neither was visible: the
# kernel stamped a clock and a link counter into every build, the
# initramfs list was rewritten on every run so the cpio and vmlinux
# were rebuilt out of unchanged inputs, and two hardening lines in
# the fragment were silently ignored by kconfig while the commit
# message said they were on.  The agent had its own: the split that
# makes the stripped agent and its symbols was keyed on whether the
# link's bytes changed, so a rebuild that reproduced the same bytes
# skipped the split and left no agent at all.
#
# These cases hold the fixes.  The kernel ones reuse the tree that is
# already built -- they measure `make kernel` on it, they do not
# build one from scratch.
#
# usage: sh test_build.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KDIR="$ROOT/kernel"
OUT="$ROOT/build/kernel"
AOUT="$ROOT/build/agent"

. "$ROOT/regress/tally.sh"
PLAN=10

ARCH=$(uname -m)
[ "$ARCH" = "x86_64" ] || skip "the guest blob is x86_64 only (this is $ARCH)"
# The version comes from the index, not from a literal typed here:
# a kernel bump would otherwise leave every path below pointing at a
# tree that is not there, and a touch of a missing file is silent.
_ver=$(awk '$1 == "guest-std" { print $2 }' "$OUT/index" 2> /dev/null)
[ -n "$_ver" ] || skip "no guest-std entry in $OUT/index (build: make kernel)"
BLOB="$OUT/Image-guest-std-$_ver"
SRCDIR="$OUT/src/linux-$_ver"
[ -f "$BLOB" ] || skip "no blob at $BLOB (build: make kernel)"
[ -x "$AOUT/scrotwmd" ] || skip "no agent (build: make agent)"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/swmbuild.XXXXXX")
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
	rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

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
# UTS_VERSION, so no two builds of one commit ever agree.
_touched=0
touch "$SRCDIR/init/version.c" 2> /dev/null && _touched=1
if [ "$_touched" -eq 1 ] &&
    (cd "$ROOT" && make kernel) > "$WORK/relink1.log" 2>&1; then
	_d3=$(sha256sum "$BLOB" | cut -d' ' -f1)
	touch "$SRCDIR/init/version.c" 2> /dev/null || _touched=0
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
# without a word, so a hardening line can be ignored while the commit
# message says it is on.  Two lines were.  A line that does not take
# must now stop the build.
# MUTEX_SPIN_ON_OWNER has no prompt and is forced on by what selects
# it, so kconfig ignores the line entirely -- the same shape as the
# two real ones, without turning anything off.
printf '%s\n' '# CONFIG_MUTEX_SPIN_ON_OWNER is not set' >> "$FRAG"
if (cd "$ROOT" && make kernel) > "$WORK/drift.log" 2>&1; then
	fail "a fragment line that did not take still built a blob"
elif grep -q "'# CONFIG_MUTEX_SPIN_ON_OWNER is not set' did not take" "$WORK/drift.log"; then
	pass "a fragment line that kconfig ignores stops the build, by name"
else
	tail -3 "$WORK/drift.log" | sed 's/^/    /'
	fail "the build failed for some other reason"
fi
cp -p "$WORK/fragment.orig" "$FRAG"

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
cp -p "$WORK/fragment.orig" "$FRAG"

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
AFULL=${MUSLROOT:-$HOME/musl-dev}/muslbuild/agent/scrotwmd.full
if [ ! -s "$AFULL" ]; then
	fail "no agent link in the musl root: $AFULL"
elif [ ! "$AFULL" -nt "$AOUT/scrotwmd" ]; then
	pass "the stripped agent is no older than the link it came from"
else
	ls -l --time-style=+%T "$AFULL" "$AOUT/scrotwmd" | sed 's/^/    /'
	fail "the agent is older than its own link"
fi

tally_done
