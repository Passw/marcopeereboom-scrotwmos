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
# test_kernel_patches.sh -- the kernel patches a session's GPU buffers in
# dom0 depend on, those the guests' console on hvc0 depends on, the one
# the monitor's hang blame depends on, and those dom0's GPU priority
# depends on, and the one that hooks NVIDIA's open driver in, are in the
# tree, each with the line the build checks in the patched source, a line
# the patch itself adds; the blame patch's three other lines too; so are
# the patches to NVIDIA's source, kernel/nvidia/patches, as the graft
# checks them (the Makefile's graft), and its pin's form.  The
# patches are one series, numbered in the order they apply, applied to
# the one pinned source every kernel is built from (the host's, guest-std
# and netvm).  A
# kernel bump that drops one fails here; one that no longer applies
# fails the build.  The constant dom0 reads before it offers modifiers
# on a part with no LLC is 1 exactly when the ASYNC patch is here.  The
# guest kernels have no kexec, which the SHUTDOWN patch's kept device
# relies on.  The source a kernel was built from, when there is one, has
# every checked line.
#
# usage: test_kernel_patches.sh [builddir]

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export LC_ALL=C
. "$ROOT/regress/tally.sh"
BUILDDIR=${1:-$ROOT/build}
PLAN=51

# The patches, by name: what each keeps dom0's frame from.
PURGE=0001-i915-no-purge-of-a-shared-object.patch
ASYNC=0002-i915-ASYNC-kept-on-a-part-with-no-LLC.patch
# What each keeps a guest whose console is hvc0 from: losing every line
# before the console port is up; a panic spinning on a lock a stopped
# CPU holds; losing "reboot: Power down" to the core's reset; init
# started before the console port is, with no stdin, stdout or stderr.
HVCLIST=0003-virtio_console-the-console-port-listed-before-hvc.patch
PANIC=0004-virtio_console-a-panic-waits-a-bounded-time.patch
SHUTDOWN=0005-virtio_console-the-console-port-kept-at-shutdown.patch
BOOTWAIT=0006-virtio_console-the-console-port-waited-for-at-boot.patch
# What it gives the monitor: every hang named by the live process that
# made the context, or by no one (doc/design-gpu-blame.md).
BLAME=0007-i915-a-GPU-hang-names-the-live-process.patch
# What they give dom0's compositor, which has no capabilities: its
# contexts raised above normal, as the holder of the display's master
# file (doc/design-dom0-priority.md): the DRM core's rule, and i915's and
# xe's calls of it.
PRIO_DRM=0008-drm-priority-by-the-master-s-file.patch
PRIO_I915=0009-i915-priority-by-the-master-s-file.patch
PRIO_XE=0010-xe-priority-by-the-master-s-file.patch
# What it gives a guest with a whole NVIDIA GPU: NVIDIA's open driver,
# grafted at drivers/gpu/nvidia-open by the Makefile, built
# in after drm/ (doc/design-vfio-copyout.md, decision 1).
NVHOOK=0011-gpu-NVIDIA-s-open-driver-built-in-after-drm.patch
# What it gives every kernel on a CPU with ITS: its thunk pages
# read-only once written, with no modules (no W+X pages).
ITS_ROX=0012-x86-ITS-thunk-pages-read-only-with-no-modules.patch
# What it gives a guest with a whole GPU: the card alive after a host's
# suspend-to-idle, where D3 kills its firmware (doc/design-gpu-handoff.md).
VFIO_S2IDLE=0013-vfio-pci-a-held-device-stays-in-D0-through-suspend-to-idle.patch
# What it gives the build: zstd at the level the build asks, not kbuild's
# -19 and -22, which cost minutes for a large initramfs.
ZSTD_LEVEL=0014-kbuild-zstd-at-the-level-ZSTD-says.patch
# What it gives the build: a second installer build, its initramfs a list
# with a colon in a name (xbps's keys), not stopped by the first's
# dependency file.
DEP_COLON=0015-kbuild-an-initramfs-list-s-file-names-escaped-in-its-dependencies.patch
# What it gives F8: an Intel NUC11's fan and board temperatures, which its
# BIOS gives the OS no other way.
NUC_EC=0016-hwmon-the-fan-and-temperatures-of-an-Intel-NUC-s-EC.patch
# What it gives F8: the GPU's RAPL zone on a boot whose GPU has not drawn
# when the driver probes.
RAPL_GPU=0017-powercap-the-graphics-plane-kept-before-its-GPU-has-run.patch
# What it keeps dom0's kernel from: an app's nf_tables, ctnetlink and the
# rest of nfnetlink, reached by a user namespace and a net namespace of
# its own.  The cost: netfilter in a user namespace, rootless, is gone.
NFNL_INIT=0018-netfilter-nfnetlink-s-commands-from-the-init-user-namespace-alone.patch
NAMED="$PURGE $ASYNC $HVCLIST $PANIC $SHUTDOWN $BOOTWAIT $BLAME $PRIO_DRM
    $PRIO_I915 $PRIO_XE $NVHOOK $ITS_ROX $VFIO_S2IDLE $ZSTD_LEVEL $DEP_COLON
    $NUC_EC $RAPL_GPU $NFNL_INIT"

# The BLAME patch's other three lines, each file and the line it adds:
# the error state's lookup, the notice ahead of mark_guilty's returns,
# and the notice of a context the GuC reset and i915 ignores.
BLAME_LINES="drivers/gpu/drm/i915/i915_gpu_error.c|	task = pid_task(ctx->pid, PIDTYPE_TGID);
drivers/gpu/drm/i915/gt/intel_reset.c|	i915_gem_context_hang_notice(rq->context);
drivers/gpu/drm/i915/gt/uc/intel_guc_submission.c|		i915_gem_context_hang_notice(ce);"

# A patch's checked line: one, in a file the patch changes, a line the
# patch itself adds.  Prints why not, or nothing.
check_line() {
	_c=$(grep -c '^Check: ' "$1")
	_f=$(sed -n 's/^Check: \([^ ]*\) .*/\1/p' "$1")
	_t=$(sed -n 's/^Check: [^ ]* //p' "$1")
	if [ "$_c" != 1 ] || [ -z "$_t" ]; then
		echo "$_c Check lines, not one"
	elif ! grep -qxF "+++ b/$_f" "$1"; then
		echo "it checks $_f, a file it does not change"
	elif ! grep '^+' "$1" | grep -qF -- "$_t"; then
		echo "it checks a line it does not add: $_t"
	fi
}

for _n in $NAMED; do
	_p="$ROOT/kernel/patches/$_n"
	if [ ! -f "$_p" ]; then
		fail "$_n is not in kernel/patches"
	elif _why=$(check_line "$_p") && [ -n "$_why" ]; then
		fail "$_n: $_why"
	else
		pass "$_n: the build checks a line it adds"
	fi
done

# The BLAME patch adds its other three lines, each in its file.
_n=0
while IFS='|' read -r _f _t; do
	grep -qxF "+++ b/$_f" "$ROOT/kernel/patches/$BLAME" &&
	    grep '^+' "$ROOT/kernel/patches/$BLAME" | grep -qxF -- "+$_t" ||
	    { _n=$((_n + 1)); echo "  $BLAME does not add to $_f: $_t"; }
done <<EOF
$BLAME_LINES
EOF
[ $_n = 0 ] && pass "$BLAME adds its three other lines" ||
    fail "$BLAME lacks $_n of its three other lines"

# Every patch in the tree, these ten or another, has such a line.
_n=0
for _p in "$ROOT"/kernel/patches/*.patch; do
	[ -f "$_p" ] || continue
	_why=$(check_line "$_p")
	[ -z "$_why" ] || { _n=$((_n + 1)); echo "  $(basename "$_p"): $_why"; }
done
[ $_n = 0 ] && pass "every kernel patch checks a line it adds" ||
    fail "$_n kernel patches do not check a line they add"

# dom0 writes cpu.max for a gfx VM slot and for session_cpu_max: a dom0
# kernel with no CFS_BANDWIDTH has no such file, and the launch fails.
if grep -qx 'CONFIG_CFS_BANDWIDTH=y' "$ROOT/kernel/host.fragment"; then
	pass "dom0's kernel has cpu.max"
else
	fail "kernel/host.fragment has no CFS_BANDWIDTH: no cpu.max in dom0"
fi

# NVIDIA's driver's pin: its version and the sha256 of its source.
if grep -qxE '[0-9]+.[0-9]+.[0-9]+ [0-9a-f]{64}' \
    "$ROOT/kernel/nvidia/upstream"; then
	pass "kernel/nvidia/upstream is a version and a sha256"
else
	fail "kernel/nvidia/upstream is not a version and a sha256"
fi

# Every patch to NVIDIA's source has such a line, as the graft checks.
_n=0
for _p in "$ROOT"/kernel/nvidia/patches/*.patch; do
	[ -f "$_p" ] || { _n=$((_n + 1)); echo "  no NVIDIA patch"; continue; }
	_why=$(check_line "$_p")
	[ -z "$_why" ] || { _n=$((_n + 1)); echo "  $(basename "$_p"): $_why"; }
done
[ $_n = 0 ] && pass "every NVIDIA patch checks a line it adds" ||
    fail "$_n NVIDIA patches do not check a line they add"

# The build's version check (the Makefile's nvidia_pin_said), on an
# xbps-install and xbps-query of our own first in PATH, so no mirror is
# read: MIRROR's index synced into the check's own root and read from it;
# the mirror's nvidia at the pin's version passes, another refuses, and with
# no MIRROR given the default mirror is the one asked.
_w=$(mktemp -d "${TMPDIR:-/tmp}/tkp.XXXXXX")
_v=$(cut -d' ' -f1 "$ROOT/kernel/nvidia/upstream")
_def=$(sed -n 's/^MIRROR ?= //p' "$ROOT/Makefile")
pin_said() {
	printf '#!/bin/sh\necho "$*" > %s/sync\n' "$_w" > "$_w/xbps-install"
	printf '#!/bin/sh\necho "$*" > %s/args\necho %s\n' "$_w" "$1" \
	    > "$_w/xbps-query"
	chmod 0755 "$_w/xbps-install" "$_w/xbps-query"
	env -u MAKEFLAGS -u MFLAGS -u MIRROR PATH="$_w:$PATH" make -s \
	    -C "$ROOT" BUILDDIR="$_w/b" MUSLROOT="$_w/m" $2 \
	    --eval 'tkp_pin: ; $(nvidia_pin_said)' tkp_pin 2>&1 | grep '^kernel:'
}
pin_said "nvidia-${_v}_1" MIRROR=http://mirror.test/current |
    grep -q "nvidia $_v is http://mirror.test/current's (nvidia-${_v}_1)" &&
    pass "the version check passes the mirror's nvidia $_v" ||
    fail "the version check refused the mirror's nvidia $_v"
grep -qxF -- "-S -i -r $_w/b/kernel/nvpin -R http://mirror.test/current/nonfree" \
    "$_w/sync" &&
    grep -qF -- "-i -r $_w/b/kernel/nvpin -R" "$_w/args" &&
    pass "the version check syncs MIRROR's index into its own root, reads it" ||
    fail "the version check read an index it did not sync from MIRROR"
pin_said "nvidia-0.0.1_1" MIRROR=http://mirror.test/current |
    grep -q "has 'nvidia-0.0.1_1', the graft is nvidia $_v" &&
    pass "the version check refuses another nvidia" ||
    fail "the version check passed another nvidia"
[ -n "$_def" ] && pin_said "nvidia-${_v}_1" "" |
    grep -qF "nvidia $_v is $_def's (nvidia-${_v}_1)" &&
    grep -qF -- "--repository=$_def/nonfree" "$_w/args" &&
    pass "with no MIRROR the version check asks the default mirror" ||
    fail "with no MIRROR the version check did not ask the default"
rm -rf "$_w"

# dom0 offers modifiers on a part with no LLC only with the ASYNC patch.
_k=$(sed -n 's/^#define BUS_ASYNC_NO_LLC[[:space:]]*\([01]\)$/\1/p' \
    "$ROOT/bin/swm-wl/wl_session.c")
_w=0; [ -f "$ROOT/kernel/patches/$ASYNC" ] && _w=1
[ "$_k" = "$_w" ] &&
    pass "BUS_ASYNC_NO_LLC is $_k, the ASYNC patch present: $_w" ||
    fail "BUS_ASYNC_NO_LLC is '$_k', the ASYNC patch present: $_w"

# Hang blame's gate reads its forms only on the release the tree pins
# (gpu.h GPU_KERNEL_RELEASE): the pin, the patch and the gate move
# together.  The release is uname's: a pin with no sublevel (7.3) runs
# as its ".0" (7.3.0).
_r=$(sed -n 's/^#define GPU_KERNEL_RELEASE[[:space:]]*"\(.*\)"$/\1/p' \
    "$ROOT/lib/libsession/gpu.h")
_k=$(cut -d' ' -f1 "$ROOT/kernel/upstream")
case $_k in *.*.*) ;; *) _k=$_k.0 ;; esac
[ -n "$_r" ] && [ "$_r" = "$_k" ] &&
    pass "GPU_KERNEL_RELEASE is the pin's release as uname says it, $_k" ||
    fail "GPU_KERNEL_RELEASE is '$_r', the pin's release as uname says it $_k"

# The SHUTDOWN patch leaves a console's device as it is at power-off and
# restart, and resets it only under a kexec, whose next kernel must find
# it reset.  The guest kernels have no kexec at all: guest-std's
# fragment says so, netvm's is merged over it and must not turn it back
# on, and the build checks each .config against them
# (scripts/kconfig-check.sh).  A guest that gains kexec gets the reset
# the patch keeps for it; this says it has none to need.
_g="$ROOT/kernel/guest-std.fragment"
if grep -qx '# CONFIG_KEXEC is not set' "$_g" &&
    grep -qx '# CONFIG_KEXEC_FILE is not set' "$_g" &&
    ! grep -q '^CONFIG_KEXEC' "$ROOT/kernel/netvm.fragment"; then
	pass "the guest kernels, guest-std and netvm, have no kexec"
else
	fail "a guest kernel may have kexec (guest-std or netvm fragment)"
fi

# The source a kernel was built from, when it is this tree's pin and
# patches: every checked line is in it.  The tree is the Makefile's own
# KSRC, read from make, in KCACHE under the digest of its pin (the
# source's, the patches' digests, the patch loop's and the graft's recipe
# text, and on x86_64 NVIDIA's pin and patches), so one there is this
# pin's.
_src=$(make -s -C "$ROOT" BUILDDIR="$BUILDDIR" \
    --eval 'tkp_ksrc: ; @echo "tkp-src $(KSRC)"' tkp_ksrc 2>/dev/null |
    sed -n 's/^tkp-src //p')
_nvver=$(cut -d' ' -f1 "$ROOT/kernel/nvidia/upstream")
if [ -z "$_src" ] || [ ! -f "$_src/Makefile" ]; then
	_why="no source extracted at this pin and these patches: make kernel"
	# One assert a named patch, then BLAME's other lines, the graft's
	# version and its patches: what the else branch asserts.
	skip_note "$_why" $(($(set -- $NAMED; echo $#) + 3))
else
	for _n in $NAMED; do
		_f=$(sed -n 's/^Check: \([^ ]*\) .*/\1/p' "$ROOT/kernel/patches/$_n")
		_t=$(sed -n 's/^Check: [^ ]* //p' "$ROOT/kernel/patches/$_n")
		[ -n "$_t" ] && grep -qF -- "$_t" "$_src/$_f" &&
		    pass "the extracted source carries $_n" ||
		    fail "the extracted source lacks $_n ($_f)"
	done
	_n=0
	while IFS='|' read -r _f _t; do
		grep -qxF -- "$_t" "$_src/$_f" ||
		    { _n=$((_n + 1)); echo "  $_f lacks: $_t"; }
	done <<EOF
$BLAME_LINES
EOF
	[ $_n = 0 ] &&
	    pass "the extracted source carries $BLAME's three other lines" ||
	    fail "the extracted source lacks $_n of $BLAME's other lines"
	# The graft: its version the pin's, and the line each NVIDIA patch
	# checks under kernel-open in the copy at drivers/gpu/nvidia-open.
	_g="$_src/drivers/gpu/nvidia-open"
	[ "$(cat "$_g/VERSION" 2>/dev/null)" = "$_nvver" ] &&
	    pass "the graft is NVIDIA's $_nvver" ||
	    fail "the graft is not NVIDIA's $_nvver ($_g/VERSION)"
	_n=0
	for _p in "$ROOT"/kernel/nvidia/patches/*.patch; do
		_f=$(sed -n 's/^Check: kernel-open\/\([^ ]*\) .*/\1/p' "$_p")
		[ -n "$_f" ] || continue
		_t=$(sed -n 's/^Check: [^ ]* //p' "$_p")
		grep -qF -- "$_t" "$_g/$_f" ||
		    { _n=$((_n + 1)); echo "  $_g/$_f lacks: $_t"; }
	done
	[ $_n = 0 ] && pass "the graft carries each NVIDIA patch's line" ||
	    fail "the graft lacks $_n NVIDIA patches' lines"
fi

tally_done
