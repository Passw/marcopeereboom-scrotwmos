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
# build one from scratch.  The last hold the Mesa for a guest (step
# 15): the checks of what each static binary links, each refusing a
# binary built to break it; libvdrm with no device file; and the
# bounds on the agent's and the guest-std blob's sizes.
#
# usage: sh test_build.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KDIR="$ROOT/kernel"
OUT="$ROOT/build/kernel"
AOUT="$ROOT/build/agent"

. "$ROOT/regress/tally.sh"
PLAN=25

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

# ── The Mesa for a guest (doc/design-vm-guest-gpu.md) ────────────────

# What each binary links, scripts/mesa-links.sh, the check the build
# runs on swm-wl, vmm-gfx and the agent: each refusal on a binary built
# to break it, beside one built to pass, so a refusal is not a check
# that refuses everything.  zink's archive and the Venus driver's are
# small ones of the same shape: zink's names, and the Vulkan dispatch
# tables zink compiles in as every Vulkan driver does; the Venus
# driver's vn_ names.
LINKS="$ROOT/scripts/mesa-links.sh"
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
ZA="-z $WORK/mesa/libzink.a -v $WORK/mesa/libvenus.a"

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
	if sh "$LINKS" $ZA "$1" "$WORK/mesa/$2" > "$WORK/mesa/$2.out" 2>&1; then
		pass "$3"
	else
		sed 's/^/    /' "$WORK/mesa/$2.out"
		fail "$3"
	fi
}
links_refused() {
	if sh "$LINKS" $ZA "$1" "$WORK/mesa/$2" > "$WORK/mesa/$2.out" 2>&1; then
		fail "$4" "mesa-links.sh passed it"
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
TVDRM=${MUSLROOT:-$HOME/musl-dev}/muslbuild/agent/test_vdrm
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
if (cd "$ROOT" && make kernel GUEST_STD_MAX=1000) > "$WORK/ksize.log" 2>&1; then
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

tally_done
