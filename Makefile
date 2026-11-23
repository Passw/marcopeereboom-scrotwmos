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

BUILDDIR := $(CURDIR)/build
# The tree's C flags and every core by default (mk/cc.mk, mk/jobs.mk
# through it); the sub-makes share the jobs, and the suites of a run run
# at once (REGRESS_SUITES, at the end).
include $(CURDIR)/mk/cc.mk
# Rootfs for the container/ns suites; override for a nonstandard path.
ROOTFS ?= $(HOME)/scrotwmos-root

all: libcompat libswm libbus libsession libtt libkeys swm-x11 swm-wl swm-web scrotwmd scrotwmctl swmtool ttd tt swm-exchange

# The build's version, $(VERSION_FILE).
include $(CURDIR)/mk/version.mk
# The dom0's three programs and nothing else, dom0_payload_check.
include $(CURDIR)/mk/dom0-payload.mk
# A kernel's .config read back against its fragments, kconfig_check.
include $(CURDIR)/mk/kconfig.mk
# byol's tree, byol_tree; the worlds' repo, world_repo; the stick's
# firmware, live_firmware.
include $(CURDIR)/mk/byol-tree.mk
include $(CURDIR)/mk/world-repo.mk
include $(CURDIR)/mk/live-firmware.mk

# Each directory's own make, as the file it makes: the sub-make decides
# what in its directory is out of date and writes the file only when its
# bytes change (if_changed, mk/cc.mk), so the file is the edge the rest
# of the build depends on, and a sub-make with nothing to do remakes
# nothing after it.  Each name is its file.
LIBCOMPAT_A = $(BUILDDIR)/lib/libcompat/libcompat.a
LIBSWM_A = $(BUILDDIR)/lib/libswm/libswm.a
LIBBUS_A = $(BUILDDIR)/lib/libbus/libbus.a
LIBSESSION_A = $(BUILDDIR)/lib/libsession/libsession.a
LIBMONITOR_A = $(BUILDDIR)/lib/libsession/libmonitor.a
LIBTT_A = $(BUILDDIR)/lib/libtt/libtt.a
LIBKEYS_A = $(BUILDDIR)/lib/libkeys/libkeys.a
LIBSWMHACK_SO = $(BUILDDIR)/lib/libswmhack/libswmhack.so
X11_BIN = $(BUILDDIR)/bin/swm-x11/swm-x11
WL_BIN = $(BUILDDIR)/bin/swm-wl/swm-wl
WEB_BIN = $(BUILDDIR)/bin/swm-web/swm-web
SCROTWMD_BIN = $(BUILDDIR)/bin/scrotwmd/scrotwmd
SCROTWMCTL_BIN = $(BUILDDIR)/bin/scrotwmctl/scrotwmctl
TTD_BIN = $(BUILDDIR)/bin/ttd/ttd
TT_BIN = $(BUILDDIR)/bin/tt/tt
EXCHANGE_BIN = $(BUILDDIR)/bin/swm-exchange/swm-exchange
NTP_BIN = $(BUILDDIR)/bin/swm-ntp/swm-ntp
SWMTT_BIN = $(BUILDDIR)/bin/swm-tt/swm-tt
SWMTOOL_BIN = $(BUILDDIR)/installer/swmtool
# A VM kernel or an archive checked as the launcher will, from this tree.
KVERIFY = $(SWMTOOL_BIN) kernel-verify
# What the check is: a stamp it made is made again when one changes, not
# on every relink of swmtool, which is built first.
KVERIFY_SRCS = installer/kernels.c lib/libsession/kernel_blob.c \
    lib/libsession/kernel_blob.h lib/libsignify/verify.c
STUB_EFI = $(BUILDDIR)/swmstub/swmstub.efi
SWMINSTALL_EFI = $(BUILDDIR)/swmstub/swminstall.efi
BYOLSTUB_EFI = $(BUILDDIR)/swmstub/byolstub.efi
VMM_BIN = $(BUILDDIR)/vmm/swm-vmm
MKKEYS_BIN = $(BUILDDIR)/regress/mkkeys

$(LIBCOMPAT_A): FORCE
	cd lib/libcompat && $(MAKE) BUILDDIR=$(BUILDDIR)
libcompat: $(LIBCOMPAT_A)

$(LIBSWM_A): FORCE
	cd lib/libswm && $(MAKE) BUILDDIR=$(BUILDDIR)
libswm: $(LIBSWM_A)

$(LIBBUS_A): FORCE
	cd lib/libbus && $(MAKE) BUILDDIR=$(BUILDDIR)
libbus: $(LIBBUS_A)

$(LIBSESSION_A) $(LIBMONITOR_A) &: FORCE
	cd lib/libsession && $(MAKE) BUILDDIR=$(BUILDDIR)
libsession: $(LIBSESSION_A) $(LIBMONITOR_A)

$(LIBTT_A): FORCE
	cd lib/libtt && $(MAKE) BUILDDIR=$(BUILDDIR)
libtt: $(LIBTT_A)

$(LIBKEYS_A): FORCE
	cd lib/libkeys && $(MAKE) BUILDDIR=$(BUILDDIR)
libkeys: $(LIBKEYS_A)

$(X11_BIN): $(LIBSWM_A) $(LIBCOMPAT_A) $(LIBSWMHACK_SO) $(VERSION_FILE) FORCE
	cd bin/swm-x11 && $(MAKE) BUILDDIR=$(BUILDDIR) \
	    VERSION_FILE=$(VERSION_FILE)
swm-x11: $(X11_BIN)

# spectrwm's preload library: what swm-x11 spawns opens on its workspace.
$(LIBSWMHACK_SO): FORCE
	cd lib/libswmhack && $(MAKE) BUILDDIR=$(BUILDDIR)
libswmhack: $(LIBSWMHACK_SO)

$(WEB_BIN): $(LIBSWM_A) $(LIBCOMPAT_A) FORCE
	cd bin/swm-web && $(MAKE) BUILDDIR=$(BUILDDIR)
swm-web: $(WEB_BIN)

$(WL_BIN): $(LIBSWM_A) $(LIBBUS_A) $(LIBMONITOR_A) $(LIBTT_A) $(LIBSESSION_A) \
    $(LIBKEYS_A) $(LIBCOMPAT_A) $(VERSION_FILE) FORCE
	cd bin/swm-wl && $(MAKE) BUILDDIR=$(BUILDDIR) \
	    VERSION_FILE=$(VERSION_FILE)
swm-wl: $(WL_BIN)

$(SCROTWMD_BIN): $(LIBBUS_A) $(LIBCOMPAT_A) FORCE
	cd bin/scrotwmd && $(MAKE) BUILDDIR=$(BUILDDIR)
scrotwmd: $(SCROTWMD_BIN)

# The compute proof of a VM with a whole NVIDIA GPU (doc/design-gpu-
# compute.md, decision 4): built for glibc in the glibc root, with the
# compositor on NVIDIA's stack (gpu-compositor, below).
gpu-probe:
	cd bin/gpu-probe && $(MAKE) BUILDDIR=$(BUILDDIR)

# The net VM's ntpd: OpenBSD's, vendored, static, for its initramfs.
$(NTP_BIN): $(LIBSESSION_A) $(LIBCOMPAT_A) FORCE
	cd bin/swm-ntp && $(MAKE) BUILDDIR=$(BUILDDIR)
swm-ntp: $(NTP_BIN)

# ttvm's /init, swm-tt (doc/design-timemachine-place.md): static, for
# its initramfs.
$(SWMTT_BIN): $(LIBTT_A) FORCE
	cd bin/swm-tt && $(MAKE) BUILDDIR=$(BUILDDIR)
swm-tt: $(SWMTT_BIN)

$(SCROTWMCTL_BIN): $(LIBBUS_A) $(LIBCOMPAT_A) FORCE
	cd bin/scrotwmctl && $(MAKE) BUILDDIR=$(BUILDDIR)
scrotwmctl: $(SCROTWMCTL_BIN)

# byol's time travel (doc/design-byol-timetravel.md): libtt's second host.
$(TTD_BIN): $(LIBTT_A) $(LIBSESSION_A) $(LIBKEYS_A) \
    $(LIBCOMPAT_A) FORCE
	cd bin/ttd && $(MAKE) BUILDDIR=$(BUILDDIR)
ttd: $(TTD_BIN)
# tt, the same host bare: no daemon, no VM.
$(TT_BIN): $(LIBTT_A) $(LIBSESSION_A) $(LIBKEYS_A) $(LIBCOMPAT_A) FORCE
	cd bin/tt && $(MAKE) BUILDDIR=$(BUILDDIR)
tt: $(TT_BIN)

# byol's rollback at boot, in the initramfs (bin/swm-exchange).
$(EXCHANGE_BIN): FORCE
	cd bin/swm-exchange && $(MAKE) BUILDDIR=$(BUILDDIR)
swm-exchange: $(EXCHANGE_BIN)

# The appliance's proofs (make check-appliance, make install-proof) make
# TEST media unless RELEASE_KEY names a key directory: media-init reads
# the plan off fw_cfg only on TEST media.  Set here, before the stub and
# swmtool are given it.  make media and make install-media take no
# default: with no RELEASE_KEY they stop, as make release does.
CHECK_APPLIANCE_PARTS = check-appliance-media check-appliance-install \
    check-appliance-negative
# Goals of their own, never parts: the installed disk on the real
# internet, as the proof must not need it; the net VM's Wi-Fi on the
# host's own card, as few boxes have one to lend.
CHECK_APPLIANCE_APART = check-appliance-web check-appliance-wifi
PROOF_GOALS = check-appliance $(CHECK_APPLIANCE_PARTS) \
    $(CHECK_APPLIANCE_APART) install-proof
ifneq ($(filter $(PROOF_GOALS),$(MAKECMDGOALS)),)
RELEASE_KEY ?= test
endif
# A check goal's kernel key is TEST too (one of them builds the kernels
# it boots) when RELEASE_KEY names none, and only the kernel key:
# KERNEL_KEY_DEFAULT (lib/libkeys/release.mk).  Any other build that
# signs a kernel stops without RELEASE_KEY.
ifneq ($(filter check-%,$(MAKECMDGOALS)),)
KERNEL_KEY_DEFAULT = test
endif

# Host tooling: swmtool survey maps hardware to achievable isolation.
# Self-contained (libc only), so it depends on no library here.
$(SWMTOOL_BIN): $(LIBKEYS_A) FORCE
	cd installer && $(MAKE) BUILDDIR=$(BUILDDIR) RELEASE_KEY=$(RELEASE_KEY)
swmtool: $(SWMTOOL_BIN)

# The M6 appliance EFI boot stub: freestanding, its own build (no library
# here, no libc), a PE32+ EFI application.
# There is NO default release key.  A plain `make stub` names none, so the
# stub does not compile (key.c #errors: an unnamed key is a signing
# backdoor) -- the default build cannot produce a bootable stub by accident.
# A real release passes its own key here.  The RFC 8032 TEST key (secret is
# public) is reachable ONLY through the test path (check-stub below) or by an
# explicit RELEASE_KEY=test, which then complains at compile and warns on
# every boot.
RELEASE_KEY ?=
$(STUB_EFI) $(SWMINSTALL_EFI) $(BYOLSTUB_EFI) &: FORCE
	cd bin/swmstub && $(MAKE) BUILDDIR=$(BUILDDIR) RELEASE_KEY=$(RELEASE_KEY)
stub: $(STUB_EFI) $(SWMINSTALL_EFI) $(BYOLSTUB_EFI)

# The TEST key's signer (regress/mkkeys.c): a release and media signed
# with RELEASE_KEY=test.  It links libsession (beneath.c and the rest).
$(MKKEYS_BIN): $(LIBSESSION_A) $(LIBKEYS_A) $(LIBCOMPAT_A) FORCE
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) $@

# clean removes what every other goal makes, so it runs alone.
clean:
	rm -rf $(BUILDDIR)
ifneq ($(filter clean,$(MAKECMDGOALS)),)
ifneq ($(filter-out clean,$(MAKECMDGOALS)),)
$(error make clean, then make $(filter-out clean,$(MAKECMDGOALS)))
endif
endif

MANPAGES = lib/libswm/scrotwmos.conf.5 installer/swmtool.8 \
	installer/swmtool-answer.5 doc/scrotwmos.7 doc/scrotwmos-dom0.7 \
	doc/scrotwmos-byol.7 bin/swm-wl/swm-wl.1 \
	bin/swm-x11/swm-x11.1 bin/scrotwmd/scrotwmd.8 vmm/swm-vmm.8 \
	bin/scrotwmctl/scrotwmctl.1 bin/swm-web/swm-web.1 bin/swm-ntp/swm-ntp.8 \
	bin/vmm-gfx/vmm-gfx.8 bin/gpu-probe/gpu-probe.8 \
	bin/swm-tt/swm-tt.8 bin/swmstub/swmstub.8 \
	bin/ttd/ttd.8 bin/tt/tt.8

# The tree's C flags, for a script that compiles outside make.
cflags:
	@echo $(TREE_LEVEL) $(TREE_CFLAGS)

# The suites: each a goal of regress/Makefile, its name unless .goal
# says, and what it tests, its .needs, made first.  Each suite is a make
# of regress/Makefile of its own, after one make of the run's tools
# (REGRESS_SUITES, at the end).
#
# vmm first: its legs make vmm in build/vmm (test_vmm_args, vmm-brk),
# the vmm rule's, and find it made.
test.goal = check
test.needs = $(BUILDDIR)/man.lint libswm libbus libsession libcompat \
    libkeys swmtool swm-ntp scrotwmd swm-web vmm

# The man pages: mandoc's lint, warnings and up, fails the build; run
# again when a page changes.
$(BUILDDIR)/man.lint: $(MANPAGES)
	mandoc -Tlint -W warning $(MANPAGES)
	@mkdir -p $(@D) && touch $@
lint-man: $(BUILDDIR)/man.lint

check-x11.needs = swm-x11 scrotwmd libswm libbus libsession libcompat libkeys
check-wl.needs = swm-wl scrotwmd
check-e2e.needs = libbus libcompat scrotwmd
check-compositor-e2e.needs = swm-wl swm-x11 scrotwmd libcompat
check-x11-e2e.needs = swm-x11
check-container.needs = swm-wl scrotwmd libcompat
check-ns.needs = libbus libsession libcompat
check-seat.needs = swm-wl libsession libcompat

# The musl dom0 swm-wl and swm-vmm the dom0 legs run are built in their
# root (musl-dom0).  test_appliance's place leg boots ttvm
# (BACKUP_VM): its blob signed and indexed under the kernel key, and the
# pin, made again when the key changes.  The byol legs (test_byol_totp
# and the rest) lay the stubs on the TEST key (TEST_STUBS).
check-root.needs = libswm libbus libsession libcompat libkeys agent \
    swm-ntp swm-wl scrotwmd swmtool ttd tt swm-exchange musl-dom0 $(TTVM) \
    $(TEST_STUBS)

# The guest agent: scrotwmd, static, linked in the musl root against
# the dom0 prefix (the musl root section, below).  The blob and
# make guestrd's initramfs carry it as /init.
agent: $(BUILDDIR)/agent/scrotwmd

# --- the kernels (doc/building.md) -----------------------------------------
#
# A kernel flavor, signed and indexed, each step a target of its own: the
# source pinned in kernel/upstream, fetched once and held to its sha256;
# a build tree per flavor (KOBJ/<flavor>), so building one never undoes
# another; its config, the base and the fragments merged and read back
# (kconfig_check, mk/kconfig.mk), remade only when their content
# changes; the image, by kbuild's own make, which redoes only what
# changed; the blob, copied
# only when its bytes change, its signature, and its line in the signed
# index (newest first, every earlier entry kept), checked as the launcher
# will (swmtool kernel-verify).  A step that fails leaves its target unmade,
# and the next make starts there.
#
#   guest-std   a guest's: the static agent as /init
#   netvm       guest-std's config and kernel/netvm.fragment (802.1Q, no
#               IPv6, the NICs' and radios' drivers); the agent, the static
#               swm-ntp and the static wpa_supplicant (MUSL_WPA)
#   ttvm        guest-std's config and kernel/ttvm.fragment (the place's
#               file systems, no DRM or share); the static swm-tt
#               alone as /init, time travel's VM
#   gfxvm       guest-std's config and kernel/gfxvm.fragment (memcg and
#               bandwidth, no IP, disk or share); the agent as /init and
#               the gfx VM's static vmm-gfx (MUSL_GFXVM), the gfx VM's
#               (x86_64 only)
#   screen      guest-std's config and kernel/screen.fragment (no
#               network, disk or share; virtio-gpu with no KMS); the
#               static swm-screen alone as /init, the screen VM's
#               (doc/design-gfx-all-vm.md; x86_64 only)
#   host        the dom0's: the scrotwmos package's tree, swm-wl as /init,
#               and the keymap SWM_KEYMAP_LAYOUT names (default us): an
#               install's ESP keymap.xkb is served over it; an install
#               from before has none and gets this one
#   installer   the host's config and kernel/installer.fragment; the live
#               installer's tree, INSTALLER_ROOT, as its initramfs
#               (make install-media)
#
# The kernel key is KERNEL_KEY's, RELEASE_KEY's (lib/libkeys/release.mk):
# KERNEL_PUB its public half, KERNEL_SEC its secret.  KERNEL_FRAGMENT names
# another guest-std fragment to build against (test_build.sh's copy, so
# a suite never edits the tree's).
#
# KCACHE (default ~/.cache/scrotwmos/kernel) is every checkout's: the
# tarballs, the source by its pin, and each flavor's build tree by what
# makes its objects (kcache_key), so a checkout's first make takes a
# flavor another built and kbuild redoes only its initramfs and the
# link.  What it holds stays on the file system of the build, as a
# reflink copy where that has them.
KCACHE ?= $(HOME)/.cache/scrotwmos/kernel
KUPSTREAM := $(shell cat kernel/upstream 2>/dev/null)
KVER = $(word 1,$(KUPSTREAM))
KSHA = $(word 2,$(KUPSTREAM))
KOUT = $(BUILDDIR)/kernel
KTAR = $(KCACHE)/dl/linux-$(KVER).tar.xz
KSRC = $(KCACHE)/src/$(KSRCKEY)/linux-$(KVER)
KOBJ = $(KOUT)/obj
KHOSTARCH := $(shell uname -m)
KARCH = $(if $(filter aarch64,$(KHOSTARCH)),arm64,$(KHOSTARCH))
KIMAGE = $(if $(filter aarch64,$(KHOSTARCH)),Image,bzImage)
KBASE = kernel/config.base.$(KHOSTARCH)
SWM_KEYMAP_LAYOUT ?= us

# A flavor's config flavor, fragment, per-arch fragment, overlay.
kcfg = $(if $(filter installer,$(1)),host,$(if $(filter netvm \
	gfxvm screen ttvm,$(1)),guest-std,$(1)))
kfrag = $(or $(if $(filter guest-std,$(call kcfg,$(1))),$(KERNEL_FRAGMENT)), \
	kernel/$(call kcfg,$(1)).fragment)
karch = $(wildcard kernel/$(call kcfg,$(1)).fragment.$(KHOSTARCH))
kover = $(if $(filter $(1),$(call kcfg,$(1))),,kernel/$(1).fragment)
# Its initramfs source and the uid kbuild maps it from: a cpio list for a
# guest (its entries root's), a tree the build user owns for the dom0 and
# the installer.
kisrc = $(if $(filter guest-std,$(1)),$(KOUT)/initramfs.list,$(if \
	$(filter netvm gfxvm screen ttvm,$(1)),$(KOUT)/initramfs-$(1).list,$(if \
	$(filter host,$(1)),$(KOUT)/dom0root $(KOUT)/dom0.devnodes,$(strip \
	$(KOUT)/installer.list $(KOUT)/installer.devnodes))))
kiuid = $(if $(filter guest-std netvm gfxvm screen ttvm,$(1)),0,$(shell \
	id -u))
kigid = $(if $(filter guest-std netvm gfxvm screen ttvm,$(1)),0,$(shell \
	id -g))
KBLOB = $(KOUT)/Image-$(1)-$(KVER)
KDONE = $(KOUT)/.indexed-$(1)
# A flavor's build tree in KCACHE, by what makes its objects: the source,
# the base, its fragments, the check, the compiler and the linker.  Not its
# initramfs lines, a checkout's own paths, which remake only usr/ and the
# link.
kcache_key = $(shell { printf '%s %s\n' $(KSRCKEY) $(KARCH); cat $(KBASE) \
	$(call kfrag,$(1)) $(call karch,$(1)) $(call kover,$(1)) \
	mk/kconfig.mk; gcc --version; ld --version; } 2>/dev/null | \
	sha256sum | cut -c1-16)
kcache_obj = $(KCACHE)/obj/$(1)-$(call kcache_key,$(1))

# The source, held to its pin.  What a failed fetch left is removed, or
# the next make would hash it again.
$(KTAR):
	@[ -n "$(KVER)" ] && [ -n "$(KSHA)" ] || \
	    { echo "kernel: kernel/upstream malformed" >&2; exit 1; }
	@case $(KHOSTARCH) in x86_64|aarch64) ;; *) echo "kernel: unsupported" \
	    "arch: $(KHOSTARCH)" >&2; exit 1 ;; esac
	mkdir -p $(@D)
	curl -fsSL --retry 3 --retry-all-errors --proto '=https' \
	    --max-time 1800 -o $@.$$$$ \
	    https://cdn.kernel.org/pub/linux/kernel/v$(firstword $(subst ., ,$(KVER))).x/linux-$(KVER).tar.xz && \
	    mv $@.$$$$ $@ || \
	    { rm -f $@.$$$$; echo "kernel: fetching linux-$(KVER) failed" >&2; exit 1; }

# The patches to the pinned source, kernel/patches/*.patch, applied in
# name order.  Each names exactly one line it adds, "Check: <file>
# <text>" in its header.  regress/test_kernel_patches.sh holds each patch
# to its line, so a patch made again for a new kernel cannot drop its
# change and keep its name; the build checks the line in the patched
# source.  A patch that no longer applies, or that a new kernel already
# carries, fails at patch.
KPATCHES := $(sort $(wildcard kernel/patches/*.patch))

# NVIDIA's open GPU kernel driver, grafted into the source on x86_64
# (kernel/patches/0011; the graft below): its source pinned in
# kernel/nvidia/upstream, fetched once and held to its sha256 as the
# kernel's is, and its patches, kernel/nvidia/patches.  The version is
# the guest root's nvidia package's (doc/design-vfio-copyout.md, "One
# version"): the graft refuses a MIRROR whose nvidia is another.
NVUPSTREAM := $(shell cat kernel/nvidia/upstream 2>/dev/null)
NVVER = $(word 1,$(NVUPSTREAM))
NVSHA = $(word 2,$(NVUPSTREAM))
NVTAR = $(KCACHE)/dl/open-gpu-kernel-modules-$(NVVER).tar.gz
NVPATCHES := $(sort $(wildcard kernel/nvidia/patches/*.patch))
NVGRAFT = $(filter x86_64,$(KHOSTARCH))
# The patch loop's and the phases' own text (patches_apply, ksrc_patch,
# nv_unpack, nv_build, nv_graft, below), by digest: a change to one is a
# new source, as a patch's.
KRECIPE_SUM := $(shell sed -n -e '/^patches_apply = /,/^done$$/p' \
	-e '/^define \(ksrc_patch\|nv_unpack\|nv_build\|nv_graft\)$$/,/^endef$$/p' Makefile | sha256sum | \
	cut -c1-64)

# A patch by what it changes: its diff from the first file line on, so
# its header, the words and the Check line, is not a new source.
kpatch_sum = $(shell sed -n '/^\(diff \|--- \)/,$$p' $(1) | sha256sum | \
	cut -c1-64)
KPIN_LINE := $(strip $(KUPSTREAM) $(foreach p,$(KPATCHES),$(notdir $(p)) \
	$(call kpatch_sum,$(p))) recipe $(KRECIPE_SUM) \
	$(if $(NVGRAFT),nvidia $(NVUPSTREAM) $(foreach p,$(NVPATCHES), \
	$(notdir $(p)) $(call kpatch_sum,$(p)))))

$(NVTAR):
	@[ -n "$(NVVER)" ] && [ -n "$(NVSHA)" ] || \
	    { echo "kernel: kernel/nvidia/upstream malformed" >&2; exit 1; }
	mkdir -p $(@D)
	curl -fsSL --retry 3 --retry-all-errors --proto '=https' \
	    --max-time 1800 -o $@.$$$$ \
	    https://github.com/NVIDIA/open-gpu-kernel-modules/archive/refs/tags/$(NVVER).tar.gz && \
	    mv $@.$$$$ $@ || \
	    { rm -f $@.$$$$; echo "kernel: fetching open-gpu-kernel-modules" \
	    "$(NVVER) failed" >&2; exit 1; }

# MIRROR's nvidia, given or the default: the graft's version, or the
# build stops.  Its line when it is.  MIRROR's index is synced into a
# root of its own, checked with the host's keys, as gpu-fw's is: the
# host's own sync names other mirrors.
nvidia_pin_said = @r=$(KOUT)/nvpin; rm -rf $$r && install -d \
	$$r/var/db/xbps/keys && cp /var/db/xbps/keys/*.plist \
	$$r/var/db/xbps/keys/ && XBPS_ARCH=x86_64 xbps-install -S -i -r $$r \
	-R $(MIRROR)/nonfree >/dev/null 2>&1; v=$$(XBPS_ARCH=x86_64 \
	xbps-query -i -r $$r -R --repository=$(MIRROR)/nonfree -p pkgver \
	nvidia 2>/dev/null); rm -rf $$r; \
	[ "$$v" = "nvidia-$(NVVER)_$${v\#\#*_}" ] \
	&& [ -n "$${v\#\#*_}" ] || { echo "kernel: $(MIRROR)/nonfree has" \
	"'$$v', the graft is nvidia $(NVVER) (kernel/nvidia/upstream)" >&2; \
	exit 1; }; echo "kernel: nvidia $(NVVER) is $(MIRROR)'s ($$v)"

# The pin by content, the patches' digests in it, is the source's name in
# KCACHE: a checkout's new mtime on kernel/upstream is not a new kernel,
# and another pin is another tree, never this one remade.
KSRCKEY := $(shell printf '%s\n' '$(KPIN_LINE)' | sha256sum | cut -c1-16)

# Extracted once its digest is the pin's (a cached tarball is checked as
# a fetched one is), then patched and each patch's line checked, in a
# directory of its own, its work directory, that takes the source's name
# only when whole: a build cut short leaves no tree for the next make to
# trust, and its finished phases' cookies, which the next make goes on
# from (the directory is the pin's, by its digest, so they are this
# pin's).  The files
# take the time of extraction (tar -m), not the tarball's: kbuild goes by
# mtime, and a file a removed patch had changed would otherwise go back
# to an old time and keep its patched object.  One checkout extracts at a
# time, under KCACHE's lock; a tree there is whole and its pin's, so it is
# never made again, and every checkout's objects go by its one set of
# mtimes.
KTMP = $(KCACHE)/src/$(KSRCKEY).extract

# A patch series applied to a source: $(1) the patches, $(2) the tree,
# $(3) its name.  Each in name order, with no fuzz, and exactly one
# "Check: <file> <text>" line, whose text must then be in the file.
patches_apply = @for p in $(1); do \
	patch -p1 -N -s -F0 --no-backup-if-mismatch -d $(2) < $$p || \
	    { echo "kernel: $$p does not apply to $(3)" >&2; exit 1; }; \
	[ "$$(grep -c '^Check: ' $$p)" = 1 ] || \
	    { echo "kernel: $$p has not one Check line" >&2; exit 1; }; \
	f=$$(sed -n 's/^Check: \([^ ]*\) .*/\1/p' $$p); \
	t=$$(sed -n 's/^Check: [^ ]* //p' $$p); \
	[ -n "$$t" ] && grep -qF -- "$$t" "$(2)/$$f" || \
	    { echo "kernel: $$p: its Check line is not in $$f" >&2; \
	    exit 1; }; \
	echo "kernel: patched with $$(basename $$p)"; \
done

# NVIDIA's driver grafted into the extracted source, before it takes
# its name (kernel/patches/0011's DRM_NVIDIA_OPEN), in a directory of its
# own in the source's work directory: its patches, its version.mk held to
# the pin; its two core objects built by NVIDIA's own makefiles, stamped
# as the kernel is (no user, host or clock), so two grafts are byte for
# byte one; kernel-open copied to drivers/gpu/nvidia-open with every link
# resolved, without its module makefile, dkms.conf or nvidia-peermem
# (InfiniBand); nvidia-uvm (CUDA's unified memory) stays, a module for a
# kernel that inserts it on the session's word
# (doc/design-gpu-compute.md).  In nv-modeset-kernel.o the globals it
# shares with nv-kernel.o, and its own xz decoder (lib/xz's names), are
# made local: linked once into vmlinux they would be defined twice.
# Module.symvers beside it: every EXPORT_SYMBOL* of the source, for
# conftest.sh's export checks, as there is none without modules
# (kernel/nvidia/patches/0002).  NVIDIA's make takes its jobs from this
# make's jobserver, and nothing else of our command line.
NVG = $(KTMP)/nvgraft
NVSRC = $(NVG)/open-gpu-kernel-modules-$(NVVER)
NVKSRC = $(KTMP)/linux-$(KVER)
NVDST = $(NVKSRC)/drivers/gpu/nvidia-open
NVSTAMPS = NV_BUILD_USER=swm NV_BUILD_HOST=scrotwmos \
	DATE='echo Thu Jan  1 00:00:00 UTC 1970'
nv_defined = LC_ALL=C awk '$$2 ~ /^[TDRB]$$/ { print $$3 }' | LC_ALL=C sort -u

# The kernel's source, extracted and patched: one phase, as a patch that
# fails leaves a tree no other patch can be applied to.
define ksrc_patch
	@got=$$(sha256sum $(KTAR) | cut -d' ' -f1); [ "$$got" = "$(KSHA)" ] || \
	    { rm -f $(KTAR); echo "kernel: linux-$(KVER).tar.xz hash" \
	    "mismatch: $$got" >&2; exit 1; }
	rm -rf $(KTMP)/linux-$(KVER) $@ && mkdir -p $(KTMP)
	tar -C $(KTMP) -xmf $(KTAR)
	$(call patches_apply,$(KPATCHES),$(KTMP)/linux-$(KVER),linux-$(KVER))
	touch $@
endef

define nv_unpack
	@got=$$(sha256sum $(NVTAR) | cut -d' ' -f1); [ "$$got" = "$(NVSHA)" ] \
	    || { rm -f $(NVTAR); echo "kernel: open-gpu-kernel-modules" \
	    "$(NVVER) hash mismatch: $$got" >&2; exit 1; }
	$(nvidia_pin_said)
	rm -rf $(NVSRC) $@ && mkdir -p $(NVG)
	tar -C $(NVG) -xmzf $(NVTAR)
	$(call patches_apply,$(NVPATCHES),$(NVSRC),open-gpu-kernel-modules-$(NVVER))
	@v=$$(sed -n 's/^NVIDIA_VERSION = //p' $(NVSRC)/version.mk); \
	    [ "$$v" = "$(NVVER)" ] || { echo "kernel: NVIDIA's version.mk" \
	    "says '$$v', the pin $(NVVER)" >&2; exit 1; }
	touch $@
endef

define nv_build
	rm -f $@
	env $(SUB_ENV) make -C $(NVSRC) \
	    $(NVSTAMPS) kernel-open/nvidia/nv-kernel.o_binary \
	    kernel-open/nvidia-modeset/nv-modeset-kernel.o_binary \
	    > $(NVG)/core.log 2>&1 || { tail -20 $(NVG)/core.log >&2; \
	    echo "kernel: NVIDIA's core objects did not build" >&2; exit 1; }
	touch $@
endef

define nv_graft
	rm -rf $(NVDST) $@
	cp -RL $(NVSRC)/kernel-open $(NVDST)
	rm -rf $(addprefix $(NVDST)/,Makefile dkms.conf nvidia-peermem)
	nm $(NVDST)/nvidia/nv-kernel.o_binary | $(nv_defined) > $(NVG)/k.syms
	nm $(NVDST)/nvidia-modeset/nv-modeset-kernel.o_binary | \
	    $(nv_defined) > $(NVG)/m.syms
	{ comm -12 $(NVG)/k.syms $(NVG)/m.syms; grep '^xz_' $(NVG)/m.syms || \
	    :; } | LC_ALL=C sort -u > $(NVG)/local.syms
	test -s $(NVG)/local.syms
	objcopy --localize-symbols=$(NVG)/local.syms \
	    $(NVDST)/nvidia-modeset/nv-modeset-kernel.o_binary
	@echo "kernel: $$(wc -l < $(NVG)/local.syms) of" \
	    "nv-modeset-kernel.o's globals made local"
	cd $(NVKSRC) && LC_ALL=C grep -rhoE --include='*.c' \
	    --include='*.h' \
	    'EXPORT_SYMBOL(_GPL|_NS|_NS_GPL)?\( *[A-Za-z_][A-Za-z0-9_]*' . | \
	    LC_ALL=C awk -F'(' '{ gsub(/ /, "", $$2); t = $$1; \
	    sub(/_NS/, "", t); print $$2 "\t" t }' | LC_ALL=C sort -u | \
	    LC_ALL=C awk -F'\t' \
	    '{ printf "0x00000000\t%s\tvmlinux\t%s\t\n", $$1, $$2 }' \
	    > $(NVDST)/Module.symvers
	echo $(NVVER) > $(NVDST)/VERSION
	@echo "kernel: NVIDIA's $(NVVER) at drivers/gpu/nvidia-open" \
	    "($$(wc -l < $(NVDST)/Module.symvers) exported symbols listed)"
	touch $@
endef

# The phases, a cookie each in the work directory: the kernel's source,
# NVIDIA's, its core objects, the graft.  NVIDIA's are made beside the
# kernel's, at once; the graft needs both: its own, and the patched
# source's cookie beside the tree it grafts into.
$(KTMP)/.patched: | $(KTAR)
	$(ksrc_patch)
$(NVG)/.unpacked: | $(NVTAR)
	$(nv_unpack)
$(NVG)/.built: $(NVG)/.unpacked
	$(nv_build)
$(NVG)/.grafted: $(NVG)/.built $(dir $(NVKSRC)).patched
	$(nv_graft)

ifeq ($(KSRC_LOCKED),)
$(KSRC)/Makefile: | $(KTAR) $(if $(NVGRAFT),$(NVTAR))
	@mkdir -p $(KCACHE)/src
	@flock $(KCACHE)/src/.lock $(MAKE) --no-print-directory KSRC_LOCKED=1 $@
else
# Under the lock, the phases are the tree's only while it is not there:
# another checkout may have made it while this one waited.
$(KSRC)/Makefile: $(if $(wildcard $(KSRC)/Makefile),,$(KTMP)/.patched \
    $(if $(NVGRAFT),$(NVG)/.grafted))
	mkdir -p $(dir $(KSRC)) && mv -T $(KTMP)/linux-$(KVER) $(KSRC) && \
	    rm -rf $(KTMP)
	touch $@
	@ls -dt $(KCACHE)/src/???????????????? 2>/dev/null | tail -n +3 | \
	    while read -r d; do [ -z "$$(find "$$d" -maxdepth 0 -mtime +0)" ] \
	    || rm -rf -- "$$d"; done
	@for d in $(KCACHE)/src/????????????????.extract; do \
	    [ -d "$$d" ] && [ -n "$$(find "$$d" -maxdepth 0 -mtime +0)" ] \
	    && rm -rf -- "$$d"; done; :
endif

# The base: on an arch with none, the kernel's defconfig, kept in the tree
# so later builds are deterministic.
$(KBASE): | $(KSRC)/Makefile
	rm -rf $(KOBJ)/defconfig
	$(KMAKE) -C $(KSRC) O=$(KOBJ)/defconfig ARCH=$(KARCH) defconfig >/dev/null
	cp $(KOBJ)/defconfig/.config $@

# A program into the kernel's tree, a guest's /init or the net VM's
# swm-ntp: static, and copied only when it changes (mtime kept), so an
# unchanged agent is an unchanged initramfs.  The lists are written only
# when their lines change: kbuild names them as the cpio's prerequisites.
define static_check
@! readelf -l $< | grep -q INTERP || \
    { echo "kernel: $< is not static" >&2; exit 1; }
endef
define copy_changed
mkdir -p $(@D)
cmp -s $< $@ || cp -p $< $@
endef
$(KOUT)/init: $(BUILDDIR)/agent/scrotwmd
	$(static_check)
	$(copy_changed)
$(KOUT)/swm-ntp: $(BUILDDIR)/bin/swm-ntp/swm-ntp
	$(static_check)
	@$(call b1_no_mesa,$<,swm-ntp)
	$(copy_changed)
# The screen VM's /init: the agent build's swm-screen, its checks passed
# there (bin/scrotwmd/Makefile).
$(KOUT)/swm-screen: $(BUILDDIR)/agent/swm-screen
	$(static_check)
	$(copy_changed)
$(KOUT)/swm-tt: $(BUILDDIR)/bin/swm-tt/swm-tt
	$(static_check)
	@$(call tt_no_key,$<)
	$(copy_changed)
# A guest's list, with $(1) as its /init after /dev, its console and /proc.
kdevs = dir /dev 0755 0 0\nnod /dev/console 0600 0 0 c 5 1\ndir /proc 0755 0 0\n
klist = $(kdevs)file /init $(1) 0755 0 0\n
KLIST = $(call klist,$(KOUT)/init)
# guest-std's modules: NVIDIA's driver (doc/design-gpu-compute.md,
# decision 2) and nouveau behind it (kernel/guest-std.fragment.x86_64),
# built by its kernel's own build and carried in its initramfs under
# /lib/modules/<release>/, with /modules.gpu, the load order PID 1 reads
# when the VMM gave it the gpu-fw archive, the whole GPU's sign
# (bin/scrotwmd/guest.c modules_load), nouveau last, once the GPU is
# NVIDIA's, so that it never probes it, /modules.compute, the
# one it reads on the session's word (nvidia-uvm, decision 1), and
# /modules.kernel, the release.  The DRM helpers nouveau selects (TTM,
# the display helper, the GPU VM, the scheduler, i2c-algo-bit) have no
# prompt: with nouveau a module and nothing built in selecting them,
# they are modules too, carried first.  Each module kbuild built is in
# the lists, or the build stops: one left out is a driver absent.
# The list names them once they are built: the kernel is linked first,
# with the list as it is (a bare one when there is none yet), so that
# vmlinux.symvers, what it exports, is there for the driver's conftest
# and modpost (a stale vmlinux.o would show the driver built in); then
# the modules, then the list with them in, and the Image is linked again.
# Made again only when the config or the agent is newer: two kbuild
# passes cost forty seconds even with nothing to do, and a make media
# asks for guest-std five times.  A build that makes no module stops: a
# kernel without them draws with the CPU.
KMODS_DRM = i2c-algo-bit drm_display_helper ttm drm_exec drm_gpuvm \
	drm_ttm_helper gpu-sched
KMODS_GPU = $(KMODS_DRM) nvidia nvidia-modeset nvidia-drm nouveau
KMODS_COMPUTE = nvidia-uvm
KMODS = $(KMODS_GPU) $(KMODS_COMPUTE)
KMODDIR = $(KOUT)/modules
KMODREL = $(KOBJ)/guest-std/include/config/kernel.release
kmod_rel = $(shell cat $(KMODREL) 2>/dev/null)
kmod_lines = $(if $(shell test -s $(KMODDIR)/modules.gpu && echo y),dir /lib 0755 0 0\ndir /lib/modules 0755 0 0\ndir /lib/modules/$(kmod_rel) 0755 0 0\n$(foreach m,$(KMODS),file /lib/modules/$(kmod_rel)/$(m).ko $(KMODDIR)/$(m).ko 0644 0 0\n)file /modules.gpu $(KMODDIR)/modules.gpu 0644 0 0\nfile /modules.compute $(KMODDIR)/modules.compute 0644 0 0\nfile /modules.kernel $(KMODDIR)/modules.kernel 0644 0 0\n)
KLIST_STD = $(KLIST)$(subst \n file,\nfile,$(kmod_lines))
$(KOUT)/initramfs.list: $(KOUT)/init $(KMODDIR)/modules.gpu kernel-lists
	@printf '$(KLIST_STD)' | cmp -s - $@ 2>/dev/null || \
	    printf '$(KLIST_STD)' > $@
# Made again from its inputs alone, the config and the source (the graft
# in it): init only has to be there for the image the modules link
# against, its initramfs naming it.  The lists are written only when they
# change, so nothing after them is made again for nothing; the build's
# stamp (.built) is what is newer than its inputs.
$(KMODDIR)/modules.gpu: $(KMODDIR)/.built ;
$(KMODDIR)/.built: $(KOBJ)/guest-std/.config $(KSRC)/Makefile | $(KOUT)/init
	@[ -s $(KOUT)/initramfs.list ] || printf '$(KLIST)' > $(KOUT)/initramfs.list
	@echo "kernel: building guest-std's modules: $(KMODS)"
	@$(KMAKE) -C $(KSRC) O=$(KOBJ)/guest-std ARCH=$(KARCH) \
	    $(KBUILD_ARGS) $(KIMAGE) \
	    > $(KOBJ)/guest-std/modules.log 2>&1 && \
	    $(KMAKE) -C $(KSRC) O=$(KOBJ)/guest-std ARCH=$(KARCH) \
	    $(KBUILD_ARGS) modules \
	    >> $(KOBJ)/guest-std/modules.log 2>&1 || \
	    { tail -20 $(KOBJ)/guest-std/modules.log >&2; echo "kernel:" \
	    "guest-std's modules did not build (full log:" \
	    "$(KOBJ)/guest-std/modules.log)" >&2; exit 1; }
	@mkdir -p $(KMODDIR); o=$(KOBJ)/guest-std/modules.order; \
	    for m in $$(sed 's|.*/||;s|\.o$$||' $$o); do \
	    case " $(KMODS) " in *" $$m "*) ;; *) echo "kernel: guest-std" \
	    "built $$m, which no list carries" >&2; exit 1;; esac; done; \
	    for m in $(KMODS); do s=$$(grep "/$$m\.o$$" $$o); \
	    f=$(KOBJ)/guest-std/$${s%.o}.ko; \
	    [ -n "$$s" ] && [ -s $$f ] || { echo "kernel: guest-std built" \
	    "no $$m.ko" >&2; exit 1; }; cmp -s $$f $(KMODDIR)/$$m.ko || \
	    cp -p $$f $(KMODDIR)/$$m.ko; done
	@r=$$(cat $(KMODREL)); [ -n "$$r" ] || { echo "kernel: guest-std" \
	    "has no release" >&2; exit 1; }; \
	    printf '%s\n' "$$r" | cmp -s - $(KMODDIR)/modules.kernel \
	    2>/dev/null || printf '%s\n' "$$r" > $(KMODDIR)/modules.kernel; \
	    for m in $(KMODS_COMPUTE); do echo /lib/modules/$$r/$$m.ko; done | \
	    cmp -s - $(KMODDIR)/modules.compute 2>/dev/null || \
	    for m in $(KMODS_COMPUTE); do echo /lib/modules/$$r/$$m.ko; done > \
	    $(KMODDIR)/modules.compute; \
	    g=$(KMODDIR)/modules.gpu; \
	    for m in $(KMODS_GPU); do echo /lib/modules/$$r/$$m.ko; done \
	    > $$g.new; \
	    if cmp -s $$g.new $$g 2>/dev/null; then rm -f $$g.new; \
	    else mv $$g.new $$g; fi
	@touch $@
NETVM_LIST = $(KLIST)file /swm-ntp $(KOUT)/swm-ntp 0755 0 0\nfile \
	/wpa_supplicant $(KOUT)/wpa_supplicant 0755 0 0\n
$(KOUT)/initramfs-netvm.list: $(KOUT)/init $(KOUT)/swm-ntp \
    $(KOUT)/wpa_supplicant kernel-lists
	@printf '$(NETVM_LIST)' | cmp -s - $@ 2>/dev/null || \
	    printf '$(NETVM_LIST)' > $@
$(KOUT)/initramfs-gfxvm.list: $(KOUT)/init $(KOUT)/vmm-gfx kernel-lists
	@printf '$(KLIST)file /vmm-gfx $(KOUT)/vmm-gfx 0755 0 0\n' | \
	    cmp -s - $@ 2>/dev/null || \
	    printf '$(KLIST)file /vmm-gfx $(KOUT)/vmm-gfx 0755 0 0\n' > $@
$(KOUT)/initramfs-screen.list: $(KOUT)/swm-screen kernel-lists
	@printf '$(call klist,$(KOUT)/swm-screen)' | cmp -s - $@ 2>/dev/null || \
	    printf '$(call klist,$(KOUT)/swm-screen)' > $@
$(KOUT)/initramfs-ttvm.list: $(KOUT)/swm-tt kernel-lists
	@printf '$(call klist,$(KOUT)/swm-tt)' | cmp -s - $@ 2>/dev/null || \
	    printf '$(call klist,$(KOUT)/swm-tt)' > $@
$(KOUT)/%.devnodes:
	mkdir -p $(@D)
	printf 'nod /dev/console 0600 0 0 c 5 1\n' > $@
kernel-lists:

# The dom0's root, from the scrotwmos package (a zstd tar; its file tree,
# not the xbps plists), with no world baked in: one image serves every
# world, whose dom0.conf, dom0.fstab and hostname the stub serves as an
# initrd over these defaults (keys_config_cpio).  The keymap is the
# layout compiled to a self-contained keymap swm-wl loads at boot, so no
# xkb tree ships; mkkeymap links the host's libxkbcommon.  An empty
# resolv.conf for the dom0's DHCP client to fill.  The compositor's
# identity, PID 1's mount points, kvm the group /dev/kvm gets; /init the
# static compositor.  Held to the dom0's three programs (mk/dom0-payload.mk)
# as it will be packed.  Remade when the package or the layout changes.
cmd_mkkeymap = mkdir -p $(@D) && $(CC) $(TREE_LEVEL) $(TREE_CFLAGS) -o $@ $< \
	$$(pkg-config --cflags --libs xkbcommon) || \
	{ echo "kernel: cannot build mkkeymap (host libxkbcommon" \
	"needed)" >&2; exit 1; }
$(KOUT)/mkkeymap: regress/mkkeymap.c lib/libkeys/keys_layout.h FORCE
	$(call if_changed,mkkeymap)
$(KOUT)/keymap-layout: kernel-layout
	@case '$(SWM_KEYMAP_LAYOUT)' in '' | *[!a-z0-9_-]*) echo "kernel:" \
	    "SWM_KEYMAP_LAYOUT '$(SWM_KEYMAP_LAYOUT)' is not a layout" >&2; \
	    exit 1 ;; esac
	@mkdir -p $(@D)
	@printf '%s\n' '$(SWM_KEYMAP_LAYOUT)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(SWM_KEYMAP_LAYOUT)' > $@
kernel-layout:

# A flavor's config inputs, by content: the base, its fragments, the
# check and the initramfs lines, so a fragment put back with its old mtime
# still remakes the config, and a checkout's new mtimes on unchanged files
# do not (a cached build tree stays built).
$(KOBJ)/%/inputs: kernel-inputs
	@[ -e $(@D) ] || [ ! -d $(call kcache_obj,$*) ] || \
	    { mkdir -p $(KOBJ) && \
	    cp -a --reflink=auto $(call kcache_obj,$*) $(@D).seed && \
	    mv -T $(@D).seed $(@D) && \
	    echo "kernel: $* from $(call kcache_obj,$*)"; }
	@mkdir -p $(@D)
	@{ cat $(KBASE) $(call kfrag,$*) $(call karch,$*) $(call kover,$*) \
	    mk/kconfig.mk; printf 'CONFIG_INITRAMFS_SOURCE="$(call kisrc,$*)"\nCONFIG_INITRAMFS_ROOT_UID=$(call kiuid,$*)\nCONFIG_INITRAMFS_ROOT_GID=$(call kigid,$*)\n'; \
	    } | sha256sum | cmp -s - $@ 2>/dev/null || \
	    { cat $(KBASE) $(call kfrag,$*) $(call karch,$*) $(call kover,$*) \
	    mk/kconfig.mk; printf 'CONFIG_INITRAMFS_SOURCE="$(call kisrc,$*)"\nCONFIG_INITRAMFS_ROOT_UID=$(call kiuid,$*)\nCONFIG_INITRAMFS_ROOT_GID=$(call kigid,$*)\n'; \
	    } | sha256sum > $@
kernel-inputs:

# The config: the base, the fragments merged over it, the initramfs lines
# last, olddefconfig, and every line the fragments state read back.  A
# line that did not take is a hardening claim that is not true, and no
# config is left for the build to use.  In a kernel with modules
# (guest-std's, for NVIDIA's driver: doc/design-gpu-compute.md, decision
# 2) every =m of the base that no fragment states becomes =y, as a kernel
# with no modules takes it: a module not in the initramfs would be a
# driver absent at boot.  What a stated module alone selects is a module
# with it, carried beside it (guest-std's KMODS_DRM, above).
$(KOBJ)/%/.config: $(KOBJ)/%/inputs $(KSRC)/Makefile | $(KBASE)
	@[ -f $(call kfrag,$*) ] || { echo "kernel: no fragment at" \
	    "$(call kfrag,$*)" >&2; exit 1; }
	@[ -z "$(call kover,$*)" ] || [ -f "$(call kover,$*)" ] || \
	    { echo "kernel: no overlay at $(call kover,$*)" >&2; exit 1; }
	printf 'CONFIG_INITRAMFS_SOURCE="$(call kisrc,$*)"\nCONFIG_INITRAMFS_ROOT_UID=$(call kiuid,$*)\nCONFIG_INITRAMFS_ROOT_GID=$(call kigid,$*)\n' > $(@D)/local.fragment
	cp $(KBASE) $@
	cd $(KSRC) && ./scripts/kconfig/merge_config.sh -m -O $(@D) $@ \
	    $(abspath $(call kfrag,$*) $(call karch,$*) $(call kover,$*)) \
	    $(@D)/local.fragment >/dev/null
	$(KMAKE) -C $(KSRC) O=$(@D) ARCH=$(KARCH) olddefconfig >/dev/null
	@if grep -q '^CONFIG_MODULES=y' $@; then \
	    $(KMAKE) -C $(KSRC) O=$(@D) ARCH=$(KARCH) mod2yesconfig >/dev/null && \
	    for s in $$(cat $(call kfrag,$*) $(call karch,$*) $(call kover,$*) | \
	    sed -n 's/^CONFIG_\([A-Z0-9_]*\)=m$$/\1/p'); do \
	        $(KSRC)/scripts/config --file $@ --module $$s || exit 1; done && \
	    $(KMAKE) -C $(KSRC) O=$(@D) ARCH=$(KARCH) olddefconfig >/dev/null; fi
	$(call kconfig_check,$@,$(call kfrag,$*) $(call karch,$*), \
	    $(call kover,$*)) || { rm -f $@; exit 1; }

# The image: kbuild when its config or its initramfs changed, the only
# inputs that can, as the source is KCACHE's tree by its pin and never
# changes; the initramfs by its list and each file it names, or each entry
# of its trees, by name, size, mode, owner and mtime.  kbuild finds no work
# in an unchanged tree too, but each pass over one costs seconds, and a
# make media asks for each flavor three or four times.  Identical inputs
# give identical bytes (the blob is signed and its digest is the
# index's): no clock, user, host or link count in UTS_VERSION.
kimage_inputs = for s in $(call kisrc,$(1)); do if [ -d $$s ]; then \
	find $$s -printf '%p %s %m %U %G %T@ %l\n' | LC_ALL=C sort; else \
	cat $$s; awk '$$1 == "file" { print $$3 }' $$s | \
	xargs -r stat -c '%n %s %a %u %g %Y'; fi; done
# zstd -9 on every core, for the initramfs and the image
# (kernel/patches/0014): the installer's 632 MB initramfs in 2.8 s where
# -19 took 40, 4% larger, as fast to unpack; the same bytes whatever the
# number of threads.  On kbuild's command line: its Makefile sets ZSTD
# itself.
KBUILD_ARGS = ZSTD='zstd -9 -T0'
# kbuild is a plain make, with no -j of its own: it takes its jobs from
# this make's jobserver (MAKEFLAGS names its fifo), so the kernels built
# at once share the cores, and make -n does not run it.
KBUILD_ENV = KBUILD_BUILD_TIMESTAMP='Thu, 1 Jan 1970 00:00:00 +0000' \
	KBUILD_BUILD_USER=swm KBUILD_BUILD_HOST=scrotwmos KBUILD_BUILD_VERSION=1
# A make of a tree not ours, kbuild's or NVIDIA's, run by env with
# SUB_ENV first: its jobs from this make's jobserver, and nothing else of
# our command line or flags (a RELEASE_KEY= or a -s of ours is not the
# kernel's).  KMAKE, kbuild's, with the kernel's stamps.
SUB_ENV = -u MAKELEVEL MAKEFLAGS='$(filter -j% \
	--jobserver-auth=fifo:%,$(MAKEFLAGS))'
KMAKE = env $(SUB_ENV) $(KBUILD_ENV) make
$(KOBJ)/%/arch/$(KARCH)/boot/$(KIMAGE): $(KOBJ)/%/.config kernel-image
	@h=$$({ cat $(KOBJ)/$*/.config; $(call kimage_inputs,$*); } | \
	    sha256sum); [ -f $@ ] && \
	    [ "$$h" = "$$(cat $(KOBJ)/$*/image.inputs 2>/dev/null)" ] || { \
	    echo "kernel: building $* $(KVER) ($(KHOSTARCH))"; \
	    rm -f $(KOBJ)/$*/image.inputs; \
	    $(KMAKE) -C $(KSRC) O=$(KOBJ)/$* ARCH=$(KARCH) \
	    $(KBUILD_ARGS) $(KIMAGE) > $(KOBJ)/$*/build.log \
	    2>&1 || \
	    { tail -20 $(KOBJ)/$*/build.log >&2; echo "kernel: build failed" \
	    "(full log: $(KOBJ)/$*/build.log)" >&2; exit 1; }; \
	    printf '%s\n' "$$h" > $(KOBJ)/$*/image.inputs; }
	$(if $(KERNEL_FRAGMENT),,$(call kcache_keep,$*))
kernel-image:

# A flavor's tree into KCACHE when it has none by its key, taking its name
# only when whole, without what its link made (the images, vmlinux and
# its passes, the initramfs): a checkout's own initramfs links them again,
# and they are most of a tree.  Each flavor's three newest kept, and none
# a day old removed, so no checkout copying one loses it.  A suite's
# KERNEL_FRAGMENT build is its own, and none is kept.
KCACHE_LINKED = vmlinux vmlinux.o vmlinux.unstripped System.map .tmp_vmlinux* \
	arch/$(KARCH)/boot \
	arch/$(if $(filter aarch64,$(KHOSTARCH)),arm64,x86)/boot usr/initramfs_*
define kcache_keep
@k=$(call kcache_obj,$(1)); [ -d $$k ] || { mkdir -p $(KCACHE)/obj && \
    cp -a --reflink=auto $(KOBJ)/$(1) $$k.$$$$ && \
    (cd $$k.$$$$ && rm -rf -- $(KCACHE_LINKED)) && mv -T $$k.$$$$ $$k && \
    echo "kernel: $(1) kept in $$k" || rm -rf -- "$$k.$$$$"; }
@ls -dt $(KCACHE)/obj/$(1)-???????????????? 2>/dev/null | tail -n +4 | \
    while read -r d; do [ -z "$$(find "$$d" -maxdepth 0 -mtime +0)" ] || \
    rm -rf -- "$$d"; done
endef
# Each flavor's initramfs, there before kbuild packs it.
$(KOBJ)/guest-std/arch/$(KARCH)/boot/$(KIMAGE): $(KOUT)/initramfs.list
$(KOBJ)/netvm/arch/$(KARCH)/boot/$(KIMAGE): $(KOUT)/initramfs-netvm.list
$(KOBJ)/gfxvm/arch/$(KARCH)/boot/$(KIMAGE): $(KOUT)/initramfs-gfxvm.list
$(KOBJ)/screen/arch/$(KARCH)/boot/$(KIMAGE): $(KOUT)/initramfs-screen.list
$(KOBJ)/ttvm/arch/$(KARCH)/boot/$(KIMAGE): $(KOUT)/initramfs-ttvm.list
$(KOBJ)/installer/arch/$(KARCH)/boot/$(KIMAGE): $(KOUT)/installer.devnodes

# The blob, only when its bytes change, so what carries it (the package)
# is not made stale by a rebuild of the same bytes.
$(KOUT)/Image-%-$(KVER): $(KOBJ)/%/arch/$(KARCH)/boot/$(KIMAGE)
	cmp -s $< $@ || cp $< $@

# The kernel key's public half where the launcher pins it, the tree's
# kernel/keys/kernel.pub (kernel_blob.c, swmtool kernel-verify), as the
# package and byol's tree carry it: KERNEL_PUB, copied when its bytes
# change.  With no kernel key nothing is signed; the TEST kernel key
# says so on every make.
KPIN = kernel/keys/kernel.pub
KPIN_TEST = kernel: the TEST kernel key, whose secret is public: for testing
KERNEL_NOKEY = kernel: no kernel key: RELEASE_KEY=test for the TEST keys, \
    or RELEASE_KEY=<key directory>
$(KPIN): kernel-pin
	@[ -n '$(KERNEL_PUB)' ] || { echo "$(KERNEL_NOKEY)" >&2; exit 1; }
	@$(if $(KERNEL_PK_TEST),echo "$(KPIN_TEST)" >&2;) \
	mkdir -p $(@D) && { cmp -s $(KERNEL_PUB) $@ || cp $(KERNEL_PUB) $@; }
kernel-pin:
.PHONY: kernel-pin

# The signer (doc/building.md, "A signer").  SCROTWMOS_SIGNER empty:
# the build signs here, with KERNEL_SEC, RELEASE_SEC and INSTALLER_SEC.
# Else it is a command that signs elsewhere, run as
#     $(SCROTWMOS_SIGNER) signify kernel|installer [-e] < message > sig
#     $(SCROTWMOS_SIGNER) image r|b|i VERSION DATE < kernel > signed
# and no secret key is here.  What comes back is checked as a local
# signing is, then taken.  A key directory's alone (the TEST keys'
# secrets are in the tree), checked when a signing runs.
SCROTWMOS_SIGNER ?=
sign_dir = $(if $(filter-out test,$(RELEASE_KEY)),,{ echo \
	"SCROTWMOS_SIGNER: RELEASE_KEY=<key directory>, not the TEST keys" \
	>&2; false; } &&)
# $(call sign_signify,key,secret,message,signature[,-e]): signature made,
# by the signer as key (kernel or installer), or here with secret.
sign_signify = $(if $(SCROTWMOS_SIGNER),$(sign_dir) $(SCROTWMOS_SIGNER) \
	signify $(1) $(5) < $(3) > $(4) || { rm -f $(4); false; },signify \
	-S$(if $(5), $(5)) -s $(2) -m $(3) -x $(4))
# $(call sign_image,kind,version,date,kernel,out,secret,pub,swmtool): out,
# the kernel signed as kind (release sign's r, b or i).  The signer's
# held to the kernel sent (release verify), linked to out, which it
# never replaces, as a local release sign never does.
sign_image = $(if $(SCROTWMOS_SIGNER),$(sign_dir) $(SCROTWMOS_SIGNER) \
	image $(1) $(2) $(3) < $(4) > $(5).signer && $(8) release verify \
	-$(1) -v $(2) -d $(3) -m $(4) $(5).signer && ln $(5).signer $(5) && \
	rm -f $(5).signer || { rm -f $(5).signer; false; },$(8) release sign \
	-$(1) -s $(6) -p $(7) -v $(2) -d $(3) -o $(5) $(4))

# $(2), the signature of $(1) by the kernel key, made beside and taken
# only when it verifies under KERNEL_PUB: a secret key that is not the
# pin's signs nothing.
ksign = $(call sign_signify,kernel,$(KERNEL_SEC),$(1),$(2).new) && \
	{ signify -Vq -p $(KERNEL_PUB) -m $(1) -x $(2).new || { echo \
	"kernel: $(if $(SCROTWMOS_SIGNER),the signer's kernel key,$(KERNEL_SEC))" \
	"is not the secret half of $(KERNEL_PUB)" >&2; \
	rm -f $(2).new; false; }; } && mv $(2).new $(2)

# Its signature.
$(KOUT)/Image-%-$(KVER).sig: $(KOUT)/Image-%-$(KVER) $(KPIN)
	$(call ksign,$<,$@)

# A line of the signed index: the name $(1), its version $(2), the file
# $(3), newest first, every other entry kept; the index signed again only
# when it changed, or its signature is not the kernel key's.  A line
# already the first of its name is left where it is: two names written in
# turn would otherwise swap places each time, and an index of the same
# lines be signed again.  Any other line goes on top, as the first line of
# a name is the one the launcher and swmtool kernel-verify take.
# The file a line goes in: the installer's is its own.  The byol tree on the
# installer's media holds the index, so with the installer's line in it each
# installer would remake the next.
# The flavors are made at once, and every index is one file with its
# signature beside it: a line that writes one, or verifies a flavor from
# one (index and signature, a pair no rename replaces at once), holds
# KOUT's index lock first, until its shell ends (kindex_lock).  The
# installer's file is private to its stamp: a prerequisite made under it
# (the gpu-fw archives, in the media's one graph) writes the index.  The
# name is in double quotes, as gpu-fw's is a shell variable ($$f).
KINDEX = index
$(KOUT)/.indexed-installer: private KINDEX = installer-index
kindex_lock = exec 9> $(KOUT)/.index.lock && flock 9
define index_line
	$(kindex_lock) || exit 1; \
	sha=$$(sha256sum $(3) | cut -d' ' -f1); i=$(KOUT)/$(KINDEX); \
	l="$(1) $(2) $$sha $(notdir $(3))"; \
	[ -f $$i ] || : > $$i; \
	{ printf '%s\n' "$$l"; grep -v "^$(1) $(2) " $$i || :; } > $$i.tmp; \
	if [ -f $$i.sig ] && \
	    [ "$$(grep -m1 "^$(1) " $$i)" = "$$l" ] && \
	    signify -Vq -p $(KERNEL_PUB) -m $$i -x $$i.sig \
	    2> /dev/null; then \
		rm -f $$i.tmp; else \
		mv $$i.tmp $$i && $(call ksign,$$i,$$i.sig) || exit 1; \
	fi
endef

# Its line in the index (index_line), then the flavor checked from the
# index as the launcher will.  The stamp is newer than every input the
# flavor was made from (its config too), even when the blob's bytes did
# not change: the suites hold their sources to it.  A guest's blob is
# held to GUEST_STD_MAX first: its kernel and the agent, every VM's.
# 33817600 bytes for guest-std with its Mesa in the agent and
# NVIDIA's open driver built in (10887168 bytes of it,
# from 22930432), and a tenth more; the net VM's, the same agent, is
# under it too.  A growth past it is read before the number moves.
GUEST_STD_MAX = 37199360
# The gfx VM's, its own (doc/design-gfx-vm.md, decisions 38 and 50): the
# agent and the gfx VM's vmm-gfx (31337744 bytes unpacked), 27505664
# bytes with Venus on anv, 38388736 with NVIDIA's open driver built in
# (10883072 bytes of it), and a tenth more.  A growth past it
# is read before the number moves.
GFXVM_MAX = 42227609
# The screen VM's, its own: guest-std's kernel with no network, disk or
# share, and swm-screen, the agent's Mesa and wlroots with no input code
# (35484056 bytes unpacked), 17269760 bytes, and a tenth more.
# A growth past it is read before the number moves.
SCREEN_MAX = 18996736
$(KOUT)/.indexed-%: $(KOUT)/Image-%-$(KVER) $(KOUT)/Image-%-$(KVER).sig \
    $(KOBJ)/%/.config $(KVERIFY_SRCS) | $(SWMTOOL_BIN)
	rm -f $@
	@case $* in guest-std|netvm|ttvm) n=$$(wc -c < $<); \
	    [ "$$n" -le $(GUEST_STD_MAX) ] || { echo "kernel: $* is $$n" \
	    "bytes, more than $(GUEST_STD_MAX) (GUEST_STD_MAX): read what" \
	    "is new" >&2; exit 1; } ;; gfxvm) n=$$(wc -c < $<); \
	    [ "$$n" -le $(GFXVM_MAX) ] || { echo "kernel: $* is $$n" \
	    "bytes, more than $(GFXVM_MAX) (GFXVM_MAX): read what is" \
	    "new" >&2; exit 1; } ;; screen) n=$$(wc -c < $<); \
	    [ "$$n" -le $(SCREEN_MAX) ] || { echo "kernel: $* is $$n" \
	    "bytes, more than $(SCREEN_MAX) (SCREEN_MAX): read what is" \
	    "new" >&2; exit 1; } ;; esac
	$(call index_line,$*,$(KVER),$<)
	$(kindex_lock) && \
	    $(KVERIFY) -i $(KINDEX) $* $(KOUT)
	@echo "kernel: done -- $* $(KVER) $(KHOSTARCH)" \
	    "($$(du -h $< | cut -f1)) signed, indexed"
	touch $@

# Each step's file is kept: they are what the next make reads, not
# intermediates to remove.
.PRECIOUS: $(KOBJ)/%/inputs $(KOBJ)/%/.config \
    $(KOBJ)/%/arch/$(KARCH)/boot/$(KIMAGE) $(KOUT)/Image-%-$(KVER) \
    $(KOUT)/Image-%-$(KVER).sig $(KOUT)/.indexed-%

# Every VM's kernel: guest-std, the net VM's (the trunk, -T), ttvm
# (doc/design-timemachine-place.md), and on x86_64 the gfx VM's
# (-W; doc/design-gfx-vm.md, decision 23), whose image
# carries the gfx VM's static vmm-gfx: on x86_64 make kernel builds the
# musl root's whole static Mesa prefix first, when it is not there.  And
# the screen VM's, whose swm-screen draws on the display GPU
# through native context, Intel's alone.
KX86 = $(if $(filter x86_64,$(KHOSTARCH)),gfxvm screen)
kernel: $(call KDONE,guest-std) $(call KDONE,netvm) $(call KDONE,ttvm) \
    $(foreach f,$(KX86),$(call KDONE,$(f)))

# The kernel targets' own properties (regress/test_build.sh), after the
# kernels: it runs make kernel again, so make test does not.
check-build.needs = kernel

# The appliance kernel: the host flavor -- EFISTUB PE, CONFIG_MODULES=n,
# initramfs compiled in -- that swmstub decrypts, verifies and chainloads.
kernel-host: $(call KDONE,host)

# The install media's kernel (make install-media; INSTALLER_ROOT, the
# live tree by default).
kernel-installer: $(call KDONE,installer)

$(VMM_BIN): FORCE
	cd vmm && $(MAKE) BUILDDIR=$(BUILDDIR)
vmm: $(VMM_BIN)

# ttvm on its signed image: a place's copies over its bus
# (regress/test_backup_vm.c).  KVM, as the build user.
TTVM = vmm swm-tt $(call KDONE,ttvm)
check-backup-vm.needs = libcompat libsession libkeys swmtool ttd tt \
    swm-exchange $(TTVM)

# Time travel over 92 simulated days (regress/test_months.c): some
# six hours unpaced, so not in check-all; a test box's nightly, named in
# doc/testing.md.
check-months.needs = $(check-backup-vm.needs)

check-vm.needs = swm-wl scrotwmd libcompat vmm $(if $(KX86),agent-swap)

# A VM's frames as dma-bufs: only where the monitor reads the GPUs (PID 1
# on a kernel with pci-stub); elsewhere it fails, it never skips to a
# pass.  Not in check-all.
check-vm-dmabuf.needs = libcompat vmm

# F10's sleep and the switch's resume under QEMU, on a kept disk: make
# it with `make install-proof PHASE2=0`, copy
# build/install-proof/w/target.img, then `make check-sleep-resume
# IMG=<the copy>`.
# Not in check-all: it needs that disk.
check-sleep-resume.needs = libcompat libsession

# A VM session's own end at the power button, on the same disk:
# `make check-power-off IMG=<path>`.  Not in check-all: it needs that disk.
check-power-off.needs = libcompat libsession

# The GPUs at boot (doc/gpu.md, the driver policy) under qemu: the host
# config with a test /init that runs device_gpu_hold.  Compiles a kernel
# of its own: not in check-all.
check-gpu-hold: $(KSRC)/Makefile libsession libkeys libcompat
	sh regress/test_gpu_hold_boot.sh $(KSRC) $(KOUT)/gpuhold $(BUILDDIR)

# A device passed through VFIO (doc/design-vm-vfio.md) in nested qemu: the
# host config under an emulated IOMMU, a test /init that binds the device
# and runs swm-vmm, the guest-std blob inside; and again with the VMM's
# census build, made in a tree of its own so $(BUILDDIR)/vmm/swm-vmm
# stays the shipped one.  Compiles a kernel of its own and needs nested
# KVM: not in check-all.
check-vfio: $(KSRC)/Makefile vmm
	cd vmm && $(MAKE) BUILDDIR=$(BUILDDIR)/vfiocensus VMM_CENSUS=1
	sh regress/test_vfio_boot.sh $(KSRC) $(KOUT)/vfio $(BUILDDIR)

# check-handoff's nested builds, made here so the suite only boots them:
# L1's kernel, the host's config with no initramfs; L2's, guest-std's
# fragment with regress/l2_idle as its /init, a guest that only waits;
# and the suite's own programs, static for L1's initramfs
# (regress/Makefile, nested-handoff).  Each config is the base, its
# fragments merged over it, its initramfs lines last, olddefconfig, every
# fragment's line read back.  x86_64 only: L1 is QEMU q35 with an Intel
# IOMMU.
NEST = $(KOUT)/nested
NEST_IMAGE = arch/x86/boot/bzImage
NEST_L1 = $(NEST)/l1/$(NEST_IMAGE)
NEST_BASE = kernel/config.base.x86_64
NEST_L1_FRAGS = kernel/host.fragment kernel/host.fragment.x86_64 \
    regress/nested-l1-diag.fragment
NEST_L2_FRAGS = kernel/guest-std.fragment
# nest_config <obj> <check overlay or none> <initramfs list or none>
# <fragments>
nest_config = mkdir -p $(1) && \
	printf 'CONFIG_INITRAMFS_SOURCE="%s"\nCONFIG_INITRAMFS_ROOT_UID=0\nCONFIG_INITRAMFS_ROOT_GID=0\n' \
	    '$(3)' > $(1)/local.fragment && \
	cp $(NEST_BASE) $(1)/.config && \
	(cd $(KSRC) && ./scripts/kconfig/merge_config.sh -m -O $(1) \
	    $(1)/.config $(abspath $(4)) $(1)/local.fragment > /dev/null) && \
	$(KMAKE) -C $(KSRC) O=$(1) ARCH=x86_64 olddefconfig > /dev/null && \
	{ $(call kconfig_check,$(1)/.config,$(4),$(2)) || \
	    { rm -f $(1)/.config; exit 1; }; }
# nest_image <obj>: kbuild, which finds nothing to do when nothing changed,
# its jobs from this make's jobserver as the other kernels'.
nest_image = $(KMAKE) -C $(KSRC) O=$(1) ARCH=x86_64 \
	$(KBUILD_ARGS) bzImage > $(1)/build.log 2>&1 || \
	{ tail -20 $(1)/build.log >&2; echo "nested: build failed (full" \
	"log: $(1)/build.log)" >&2; exit 1; }
$(NEST)/l1/.config: $(NEST_BASE) $(NEST_L1_FRAGS) regress/nested-l1.fragment \
    mk/kconfig.mk $(KSRC)/Makefile
	$(call nest_config,$(@D),regress/nested-l1.fragment,,$(NEST_L1_FRAGS))
$(NEST_L1): $(NEST)/l1/.config kernel-image
	@echo "nested: L1's kernel"
	@$(call nest_image,$(NEST)/l1)
L2_IDLE = $(BUILDDIR)/regress/nested/l2_idle
$(NEST)/l2.list: kernel-lists
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) $(L2_IDLE)
	@mkdir -p $(@D)
	@printf '$(call klist,$(L2_IDLE))' | cmp -s - $@ 2>/dev/null || \
	    printf '$(call klist,$(L2_IDLE))' > $@
$(NEST)/l2/.config: $(NEST_BASE) $(NEST_L2_FRAGS) mk/kconfig.mk \
    $(KSRC)/Makefile
	$(call nest_config,$(@D),,$(NEST)/l2.list,$(NEST_L2_FRAGS))
# Always kbuild, which finds nothing to do when l2_idle is the same.
nest-l2: $(NEST)/l2/.config $(NEST)/l2.list
	@echo "nested: L2's kernel, l2_idle as its /init"
	@$(call nest_image,$(NEST)/l2)

# The GPU hand-off (doc/design-gpu-handoff.md, "Tests") in nested qemu:
# the host config under an emulated IOMMU, a bochs-display as the held
# card with a ROM the suite makes, the test build's GPU rows, a test init
# that holds it and runs the monitor's cycle, and gives it to a guest VM
# on L2's kernel, signed with the suite's own key.  Builds two kernels
# (above) and needs nested KVM: not in check-all.
check-handoff.goal = nested-handoff
check-handoff.needs = $(NEST_L1) nest-l2 vmm libsession libkeys libcompat
check-handoff:
	$(REGRESS)
	sh regress/test_handoff_boot.sh $(NEST) $(KOUT)/handoff-check $(BUILDDIR)

# The switch end to end (doc/testing.md) in nested qemu: the net VM takes
# its uplink whole from the box the dom0 holds as PID 1, so the suite runs
# in L1 (regress/test_vm_switch_boot.sh), on check-handoff's L1 kernel.
# Its swm-wl the TEST one (MUSL_WL_TEST), a TEST release's: its
# GPU_TEST_NIC row gives L1's e1000e whole.  Needs nested KVM: not in
# check-all.
check-vm-switch.needs = $(NEST_L1) scrotwmd libcompat libsession libkeys \
    $(MUSL_WL_TEST) $(MUSL_VMM)
check-vm-switch-nics.needs = $(check-vm-switch.needs)

# gpu.c's Intel ids against the pinned kernel's macros (pciids.h): the
# kernel's source only, no kernel build.
check-gpu-ids: $(KSRC)/Makefile libsession libcompat
	mkdir -p $(BUILDDIR)/regress
	$(CC) $(TREE_LEVEL) $(TREE_CFLAGS) \
	    -DPCIIDS='"$(KSRC)/include/drm/intel/pciids.h"' \
	    -o $(BUILDDIR)/regress/check_gpu_ids \
	    regress/check_gpu_ids.c $(BUILDDIR)/lib/libsession/libsession.a \
	    $(BUILDDIR)/lib/libcompat/libcompat.a
	$(BUILDDIR)/regress/check_gpu_ids

# check-fuzz, regress/Makefile's fuzz-check, and check-tsan, the device
# models under ThreadSanitizer (needs clang): regress/Makefile's alone.
check-fuzz.goal = fuzz-check

# The graft twice, from the pinned sources, each into a kernel source of
# its own, and the two compared byte for byte: the stamps hold no user,
# host or clock, and nothing else of the build may differ (x86_64 only).
CHECK_GRAFT = $(KOUT)/check-graft
check-graft: $(KSRC)/Makefile
	@[ -n "$(NVGRAFT)" ] || { echo "check-graft: x86_64 only" >&2; exit 1; }
	rm -rf $(CHECK_GRAFT)
	for i in 1 2; do \
		mkdir -p $(CHECK_GRAFT)/$$i && \
		cp -a $(KSRC) $(CHECK_GRAFT)/$$i/linux && \
		rm -rf $(CHECK_GRAFT)/$$i/linux/drivers/gpu/nvidia-open && \
		touch $(CHECK_GRAFT)/$$i/.patched && \
		$(MAKE) --no-print-directory nv-graft \
		    NVG=$(CHECK_GRAFT)/$$i/nvg \
		    NVKSRC=$(CHECK_GRAFT)/$$i/linux || exit 1; \
	done
	diff -r $(CHECK_GRAFT)/1/linux/drivers/gpu/nvidia-open \
	    $(CHECK_GRAFT)/2/linux/drivers/gpu/nvidia-open
	cmp -s $(CHECK_GRAFT)/1/linux/drivers/gpu/nvidia-open/VERSION \
	    $(KSRC)/drivers/gpu/nvidia-open/VERSION
	diff -r $(CHECK_GRAFT)/1/linux/drivers/gpu/nvidia-open \
	    $(KSRC)/drivers/gpu/nvidia-open
	@echo "check-graft: two grafts and the source's are byte for byte one"
	rm -rf $(CHECK_GRAFT)
nv-graft: $(NVG)/.grafted
.PHONY: check-graft nv-graft

check-kernel.goal = kvm-tests
check-kernel.needs = libbus libsession libcompat swmtool
check-kernel:
	$(REGRESS)
	cd regress && SWMTOOL=$(abspath $(SWMTOOL_BIN)) sh test_kernel.sh

check-install.needs = swmtool swmtool-static swm-wl scrotwmctl scrotwmd vmm \
    ttd swm-exchange kernel
check-boot.needs = swmtool swmtool-static swm-wl scrotwmctl scrotwmd vmm ttd \
    swm-exchange kernel
check-keys.needs = libkeys

# The session launcher's tests alone, as root; the installer's alone.
check-session.needs = libbus libsession libcompat libkeys
check-installer.needs = libswm libsession libcompat libkeys swmtool

# test_appliance by leg (regress/Makefile, TA_LEGS_ALL): check-ta-<leg>,
# check-ta every leg, check-ta-pr the legs a change touches; check-ta-root
# and the rest the same as root.
check-ta.needs = libswm libsession libcompat libkeys swmtool

# The stubs check-stub and check-hostboot boot: the stub's build on the
# TEST key, with its test payloads, in a directory of its own; a
# release's stubs are the stub rule's, on RELEASE_KEY.
TEST_STUB = $(BUILDDIR)/test/swmstub
TEST_STUBS = $(addprefix $(TEST_STUB)/,swmstub.efi swminstall.efi \
    byolstub.efi payload.efi rogue_initrd.efi watchdog.efi)
$(TEST_STUBS) &: FORCE
	cd bin/swmstub && $(MAKE) BUILDDIR=$(BUILDDIR)/test RELEASE_KEY=test \
	    all payload

check-stub.needs = $(TEST_STUBS) libkeys libsession libcompat

# The real host EFISTUB kernel boots through the stub (qemu/OVMF).
# Mirrors check-stub: builds only the cheap test stub key here; the host kernel
# is a precondition (make kernel-host), and the test skips cleanly when it is
# absent -- so this never compiles a 14M kernel just to skip on a boxless
# machine.  In a run that builds kernel-host (check-all), after it.
check-hostboot.needs = $(TEST_STUBS) libkeys libsession libcompat \
    $(filter kernel-host,$(RUN_GOALS))

# --- the musl dom0 (doc/building.md, "Build") -------------------------------
#
# The dom0 is musl.  Its build root is a Void musl chroot in MUSLROOT, with
# the toolchain, and in it the static wlroots/libinput prefix mk/agent.mk
# builds (bin/swm-wl/upstream's pins), one per root, every tree's.  In
# the root, against that prefix, each tree's own static swm-wl, swm-vmm,
# vmm-gfx and guest agent, in a directory of the tree's own; then the
# scrotwmos package, which carries them, their data and the signed guest
# kernels.  The root is root's: xbps-install -r, chroot and the bind mounts
# run under sudo -n.  MIRROR is where Void's packages come from, and
# the only repository each xbps call names (-i: none of a root's xbps.d,
# as a package of the root may drop one there); the host's repo keys
# are the only ones trusted.  A root is made from the MIRROR given to
# make, on its command line or in its environment, or from the default
# below when none is.
MUSLROOT ?= $(HOME)/musl-dev
# An empty MUSLROOT, as regress/Makefile passes it on when none is given,
# is the default too: never a build root in the host's /.
ifeq ($(strip $(MUSLROOT)),)
override MUSLROOT := $(HOME)/musl-dev
endif
# One spelling of it, absolute, with no "//", "." or trailing "/": the
# kernel's mount table, which the root's removals are checked against,
# has only that one.
override MUSLROOT := $(abspath $(MUSLROOT))
MIRROR ?= https://repo-fastly.voidlinux.org/current
MUSL_ARCH = x86_64-musl
# The musl root's repositories are these under the mirror; the glibc
# root's is the mirror itself.
MUSL_REPO_DIRS = /musl /musl/nonfree
MUSL_REPOS = $(foreach d,$(MUSL_REPO_DIRS),-R $(MIRROR)$(d))
# The one mirror the build root $(1) is from, printed: the repository
# of each package in its database, and each one a file of its xbps.d
# names, with its arch's suffix, one of $(2) (none when $(2) is empty),
# taken off.  Refused, the root named and each repository with its
# count, when they are not one mirror, when a repository has none of
# the suffixes, or when the root has no package.  Read on the host
# from the root's files: nothing is fetched, MIRROR given or not.  The
# repository indexes in its var/db/xbps are not read: a root installed
# over keeps the old ones, and no xbps call names their mirror (-i).
root_base = r=$$(xbps-query -r $(1) -l 2>/dev/null | awk '{ print $$2 }' | \
	while read -r v; do xbps-query -r $(1) -p repository "$$v"; done; \
	cat $(1)/etc/xbps.d/*.conf $(1)/usr/share/xbps.d/*.conf 2>/dev/null | \
	sed -n 's/^[[:space:]]*repository[[:space:]]*=[[:space:]]*//p'); \
	printf '%s\n' "$$r" | awk -v s='$(strip $(2))' -v root='$(1)' ' \
	BEGIN { ns = split(s, sf, " ") } NF { u = $$1; b = ns ? "" : u; \
	for (i = 1; i <= ns && b == ""; i++) { l = length(sf[i]); \
	if (length(u) > l && substr(u, length(u) - l + 1) == sf[i]) \
	b = substr(u, 1, length(u) - l) } if (!(u in c)) o[++n] = u; c[u]++; \
	if (b == "") bad = 1; else if (!(b in bs)) { bs[b]; nb++; base = b } } \
	END { if (n && !bad && nb == 1) { print base; exit 0 } \
	printf "%s: its packages are not from one mirror%s\n", root, \
	n ? ":" : " (no package)" > "/dev/stderr"; for (i = 1; i <= n; i++) \
	printf "    %d %s\n", c[o[i]], o[i] > "/dev/stderr"; exit 1 }'
MUSL_BD = /muslbuild
# The upstream tarballs, every tree's and every root's (mk/agent.mk's DL):
# fetched on the host as the user (dl_fetch), each held to its pin's
# digest, and bound into a root read-only at /dl, so a build there never
# fetches and cannot change what another tree unpacks.
DLCACHE ?= $(HOME)/.cache/scrotwmos/dl
dl_fetch = $(MAKE) -s -f mk/agent.mk DL=$(DLCACHE) fetch
# Everything a tree builds in the root -- its prefix, the pins' with its
# own patches, and its objects and binaries -- in a directory named by
# the tree's path, MUSL_TBD, so two trees that build in one root, one
# after the other, never link or take each other's.
# A new tree builds its prefix once.  A tree moved
# or removed leaves its directory: remove it by hand, as root.
MUSL_TBD = $(MUSL_BD)/tree$(CURDIR)
MUSLTREE = $(MUSLROOT)$(MUSL_TBD)
# The tree's prefix, the pins' built with the tree's own patches, in its
# own directory too: a prefix of every tree's links one tree's patch into
# another's binaries (virglrenderer.patch).  mk/agent.mk's
# BUILDDIR, so its dom0 prefix and its downloads are the tree's alone.
MUSL_PBD = $(MUSL_TBD)/prefix
MUSLPREFIX = $(MUSLROOT)$(MUSL_PBD)/dom0
MUSL_DOM0 = BUILDDIR=$(MUSL_TBD) DOM0=$(MUSL_PBD)/dom0
# Each step's stamp is its last act: a step that fails part way leaves
# none, and is made again.
MUSL_ROOT_DONE = $(MUSLROOT)/.root-done
MUSL_PKGS_STAMP = $(MUSLROOT)/.root-pkgs
MUSL_PREFIX_DONE = $(MUSLPREFIX)/.prefix-done
MUSL_WL = $(MUSLTREE)/bin/swm-wl/dom0/swm-wl
MUSL_VMM = $(MUSLTREE)/vmm/swm-vmm
# The TEST dom0's swm-wl, in a tree of its own in the tree's directory.
MUSL_TEST_TBD = $(MUSL_TBD)/test
MUSL_WL_TEST = $(MUSLROOT)$(MUSL_TEST_TBD)/bin/swm-wl/dom0/swm-wl
MUSL_GFX = $(MUSLTREE)/bin/vmm-gfx/vmm-gfx
MUSL_GFXVM = $(MUSLTREE)/bin/vmm-gfx/gfxvm/vmm-gfx
# The net VM's supplicant, the prefix's own (mk/agent.mk).
MUSL_WPA = $(MUSLPREFIX)/prefix/sbin/wpa_supplicant

# A build in a build root (mk/chroot.mk): root_chroot, and root_build, a
# make of its own that runs it, so this make shows its output as it comes
# and a make -n prints it alone.  The command's $ doubled, as a make
# variable holds it there.
include $(CURDIR)/mk/chroot.mk
root_build = +$(MAKE) --no-print-directory -Onone -f mk/chroot.mk root-build \
	ROOT_DIR=$(1) ROOT_CMD='$(subst $$,$$$$,$(2))' ROOT_TBD=$(3) \
	DLCACHE=$(DLCACHE) TREE_LEVEL='$(TREE_LEVEL)'
musl_chroot = $(call root_build,$(MUSLROOT),$(1),$(MUSL_TBD))

# The root: the toolchain, and the build deps of mk/agent.mk's musl stack (the
# stack itself is built from source into the prefix).  base-files lays the
# /bin, /lib and /sbin links: without it a fresh root has no /bin/sh to
# chroot into.  No eudev-libudev-devel: libudev is libudev-zero, built
# static into the prefix, and without the host's libudev.pc libinput and
# wlroots fail loud when it is missing instead of linking the dynamic one.
# libzstd-devel: the libzstd.a swmtool links static (installer/Makefile).
# libyaml-devel: the libyaml.a it links static too (swmtool vm).
# Made again when the list changes (its stamp holds it); remove MUSLROOT,
# as root, to start from nothing.
MUSL_PKGS = base-files base-devel bash bison coreutils curl dash diffutils \
	expat-devel findutils grep gzip hwids libffi-devel meson ninja patch \
	pkgconf python3 python3-Mako python3-packaging python3-yaml sed tar \
	wayland-protocols which xz libzstd-devel libyaml-devel
# Mesa's build tools, mesa_clc and vtn_bindgen2 (mk/agent.mk): LLVM and
# what turns OpenCL C into SPIR-V; and glslang, which turns the GLSL of
# the Vulkan runtime anv links into SPIR-V.  None of it is linked into
# dom0, but what it makes is (iris's and anv's shaders, pinned and
# checked), and it runs in this root as BUILD_UID, as every build here does.
# The glibc root has them too, for the overlay's iris (below).  The
# translator's major must be LLVM's.
CLC_PKGS = llvm22-devel clang22-devel SPIRV-LLVM-Translator22-devel \
	SPIRV-Tools-devel mesa-libclc glslang
MUSL_ROOT_PKGS = $(MUSL_PKGS) $(CLC_PKGS)
# A build root's package list, $(2), as its stamp in the root $(1): written
# only when the list changes, so void_root runs again then.
define root_pkgs
	@printf '%s\n' '$(2)' | cmp -s - $@ 2>/dev/null || \
	    { sudo -n install -d $(1) && \
	    printf '%s\n' '$(2)' | sudo -n tee $@ >/dev/null; }
endef
# A Void build root $(1) of XBPS_ARCH $(2): the packages $(4) from the
# repositories $(3), the host's repo keys the only ones trusted, each
# .xbps the install fetches kept with its .sig2 in the cache $(5); then
# the foreign root's triggers, which -r skips, that the toolchain needs;
# then the root's manifest, $(6).  In a root already made, xbps-install
# installs what the list adds and leaves each package the root has as
# it is, its version and its repository: it updates none.  No target
# prunes a cache: the root is made again from it (root_again).  The
# caller's stamp, $@, is its last act.
define void_root
	sudo -n rm -f $@
	sudo -n install -d $(1)/var/db/xbps/keys
	sudo -n cp /var/db/xbps/keys/*.plist $(1)/var/db/xbps/keys/
	sudo -n env XBPS_ARCH=$(2) xbps-install -y -S -i -r $(1) -c $(5) \
	    $(3) $(4)
	sudo -n env XBPS_ARCH=$(2) xbps-reconfigure -r $(1) \
	    -f base-files 2>/dev/null || :
	sudo -n chroot $(1) /usr/bin/ldconfig 2>/dev/null || :
	test -x $(1)/usr/bin/gcc
	$(call root_manifest,$(1),$(6))
endef

# The manifest of the build root $(1): every package of the root, its
# pkgver and its file's sha256 from the package database, sorted.  The
# sha256 is the .xbps archive's, as the mirror's signed index gave it at
# the install, not a digest of the files installed.
manifest_of = xbps-query -r $(1) -l | awk '{ print $$2 }' | LC_ALL=C sort | \
	while read -r v; do printf '%s %s\n' "$$v" \
	"$$(xbps-query -r $(1) -p filename-sha256 "$$v")"; done
# The manifest of the root $(1) written to $(2), a file outside the
# root, by the build, never by hand, and refused unless it holds each of
# the root's packages with a digest.  Each manifest written is kept too,
# in the directory $(2)s, named by its sha256, and no target removes
# one: the record of a root outlives the root, when it is made again
# from empty.  Its sha256 printed.
root_manifest_name = $(notdir $(basename $(1)))
define root_manifest
	sudo -n rm -f $(2).new
	@$(call manifest_of,$(1)) | sudo -n tee $(2).new >/dev/null
	@n=$$(xbps-query -r $(1) -l | wc -l); [ "$$n" -gt 0 ] && \
	    [ "$$(grep -cE '^[^ ]+ [0-9a-f]{64}$$' $(2).new)" -eq "$$n" ] || \
	    { echo "$(call root_manifest_name,$(2)): the manifest does not" \
	    "hold each of the root's $$n packages" >&2; exit 1; }
	@s=$$(sha256sum < $(2).new | cut -c1-64) && \
	    sudo -n install -d $(2)s && { sudo -n test -e $(2)s/$$s || \
	    sudo -n cp $(2).new $(2)s/$$s; }
	sudo -n mv $(2).new $(2)
	@echo "$(call root_manifest_name,$(2)): manifest $$(sha256sum < $(2))"
endef
# The host's Void repository keys, /var/db/xbps/keys, each written as
# the PEM its plist holds into the directory $(1), and refused unless
# there is one and each is a public key.  They are the only keys a
# cache's file is checked with: none of the cache's or the mirror's.
define host_keys
	sudo -n install -d $(1)
	@set -- /var/db/xbps/keys/*.plist; [ -f "$$1" ] || { echo "no Void" \
	    "key in /var/db/xbps/keys" >&2; exit 1; }; for k; do \
	    p=$(1)/$${k##*/}.pem; awk '/<key>public-key<\/key>/ { f = 1; \
	    next } f && sub(/.*<data>/, "") { d = 1 } d { e = \
	    sub(/<\/data>.*/, ""); print; if (e) exit }' "$$k" | \
	    tr -d ' \t\n' | openssl base64 -d -A | \
	    sudo -n tee "$$p" >/dev/null && \
	    [ "$$(head -n 1 "$$p")" = '-----BEGIN PUBLIC KEY-----' ] || \
	    { echo "$$k: not a Void key" >&2; exit 1; }; done
endef
# The build root $(1) of XBPS_ARCH $(2) made again from its cache $(4)
# alone, from no mirror, in the empty $(1).again: each package its
# manifest $(3) names copied from the cache with its .sig2, held to the
# manifest's sha256, and its .sig2 verified with one of the host's Void
# keys (host_keys), as xbps verifies a file it fetches; then the copies
# made a local repository, and the package list $(5) installed from it.
# xbps checks no signature of a local repository, so this is the check.
# The root made again must have the manifest $(3), byte for byte.
# $(1).again is removed after, or left on a failure to be read, and
# removed by the next run.
define root_again
	$(call no_mounts,$(1).again)
	sudo -n rm -rf --one-file-system $(1).again
	sudo -n install -d $(1).again/repo
	$(call host_keys,$(1).again/keys)
	@while read -r v s; do set -- $(strip $(4))/$$v.*.xbps; \
	    [ $$# -eq 1 ] && [ -f "$$1" ] || { echo "$(notdir $(1)): the" \
	    "cache $(strip $(4)) has no one file of $$v" >&2; exit 1; }; \
	    [ -f "$$1.sig2" ] || { echo "$(notdir $(1)): $$1 has no" \
	    ".sig2" >&2; exit 1; }; \
	    f=$(1).again/repo/$${1##*/}; sudo -n cp "$$1" "$$1.sig2" \
	    $(1).again/repo/ && \
	    [ "$$(sha256sum < "$$f" | cut -c1-64)" = "$$s" ] || { \
	    echo "$(notdir $(1)): $$1 is not the manifest's sha256" >&2; \
	    exit 1; }; for k in $(1).again/keys/*.pem; do openssl dgst \
	    -sha256 -verify "$$k" -signature "$$f.sig2" "$$f" \
	    >/dev/null 2>&1 && continue 2; done; echo "$(notdir $(1)):" \
	    "$$1.sig2 is not a signature of a host's Void key" >&2; \
	    exit 1; done < $(3)
	sudo -n env XBPS_ARCH=$(2) xbps-rindex -a $(1).again/repo/*.xbps \
	    >/dev/null
	o=$$(sudo -n env XBPS_ARCH=$(2) xbps-install -y -S -i \
	    -r $(1).again/root -R $(1).again/repo $(5) 2>&1) || \
	    { printf '%s\n' "$$o" >&2; exit 1; }
	@$(call manifest_of,$(1).again/root) | cmp -s - $(3) || { \
	    echo "$(notdir $(1)): made again from its cache, its manifest" \
	    "is not $(3)" >&2; exit 1; }
	sudo -n rm -rf --one-file-system $(1).again
	@echo "$(notdir $(1)): made again from its cache, the manifest's" \
	    "bytes"
endef

# The musl root keeps its cache where xbps does, in the root, which no
# target removes; its manifest is beside it.
MUSL_CACHE = $(MUSLROOT)/var/cache/xbps
MUSL_MANIFEST = $(MUSLROOT).manifest
$(MUSL_PKGS_STAMP): musl-pkgs-stamp
	$(call root_pkgs,$(MUSLROOT),$(MUSL_ROOT_PKGS))
musl-pkgs-stamp:

$(MUSL_ROOT_DONE): $(MUSL_PKGS_STAMP)
	$(call void_root,$(MUSLROOT),$(MUSL_ARCH),$(MUSL_REPOS), \
	    $(MUSL_ROOT_PKGS),$(MUSL_CACHE),$(MUSL_MANIFEST))
	sudo -n touch $@

# Written by void_root, and again when the package database changes.
$(MUSL_MANIFEST): $(wildcard $(MUSLROOT)/var/db/xbps/pkgdb-*.plist) \
    | $(MUSL_ROOT_DONE)
	$(call root_manifest,$(MUSLROOT),$@)

musl-root-again: $(MUSL_MANIFEST)
	$(call root_again,$(MUSLROOT),$(MUSL_ARCH),$(MUSL_MANIFEST), \
	    $(MUSL_CACHE),$(MUSL_ROOT_PKGS))

# Each root is from one mirror (root_base), and the glibc root from the
# musl root's, held on every make before anything is built in either: a
# root installed over from another mirror holds packages of two.  The
# musl root is installed over when its list changes, which leaves each
# package it has, so only one made from empty is from one mirror again.
# A MIRROR, given or the default, that is not the roots' is said, not
# refused: a changed MIRROR alone makes no root again.
mirror_other = [ "$$b" = '$(MIRROR)' ] || \
	echo "$(1): made from $$b, not MIRROR ($(MIRROR)), which makes no" \
	"root again alone" >&2
musl-root-mirror: | $(MUSL_ROOT_DONE)
	@b=$$($(call root_base,$(MUSLROOT),$(MUSL_REPO_DIRS))) || { echo \
	    "musl-root: make it again from empty, from one mirror: remove" \
	    "$(MUSLROOT) as root, its glibc root with it, then make" \
	    "musl-root MIRROR=<the mirror>" >&2; exit 1; }; \
	$(call mirror_other,musl-root)

# mk/agent.mk fetches its sources from inside the root: the host's
# resolver, or no name resolves there.  It keeps a stamp per library and
# rebuilds only what changed; this one says it ran to its end.
# A library whose files are gone from the prefix, its stamp standing,
# builds again (mk/prefix.mk); this stamp is made again then,
# or mk/agent.mk would not run to see it.  Read from the host: the
# stamps and the lists of what each library installed are the root's.
# The CLC packages' pkgvers are read from the root's database here
# (clc_pkgver).
MUSL_AGENT = make -f mk/agent.mk BUILDDIR=$(MUSL_PBD) DL=/dl \
	CLC_PKGVER=$(call clc_pkgver,$(MUSLROOT))
include $(CURDIR)/mk/prefix.mk
MUSL_PREFIX_GONE := $(strip $(if $(wildcard $(MUSL_PREFIX_DONE)), \
	$(call prefix_gone,$(MUSLPREFIX),$(shell awk \
	'$$1 ~ /^[a-z]/ { print $$1 }' bin/swm-wl/upstream))))
# What mesa_clc, vtn_bindgen2 and glslangValidator made for iris and anv,
# checked again here, out of the root, with the host's sha256sum: the
# root's build made it, and its own tools are its word.  That no output
# is missing from the list, mk/agent.mk checks.
MESA_BUILD = $(MUSLPREFIX)/src/mesa-$(shell awk '$$1 == "mesa" \
	{ print $$2 }' bin/swm-wl/upstream)/build-static
MESA_SHADERS_HOST = [ -s bin/swm-wl/mesa-shaders.sha256 ] && \
	sudo -n sh -c 'cd $(MESA_BUILD) && sha256sum -c --quiet --strict' \
	< bin/swm-wl/mesa-shaders.sha256 || \
	{ echo "musl-root: iris's and anv's generated shaders do not" \
	"match bin/swm-wl/mesa-shaders.sha256, checked from the host" >&2; \
	exit 1; }
$(MUSL_PREFIX_DONE): $(MUSL_ROOT_DONE) mk/agent.mk mk/cc.mk mk/jobs.mk \
    bin/swm-wl/upstream bin/swm-wl/wpa_supplicant.config \
    $(if $(MUSL_PREFIX_GONE),root-prefix-gone) \
    $(wildcard bin/swm-wl/*.patch) bin/swm-wl/virglrenderer.audit \
    bin/swm-wl/mesa-shaders.sha256 \
    $(wildcard $(MUSLROOT)/var/db/xbps/pkgdb-*.plist) | $(MUSL_MANIFEST) \
    musl-root-mirror
	sudo -n rm -f $@
	$(dl_fetch)
	$(call musl_chroot,$(MUSL_AGENT))
	test -x $(MUSLPREFIX)/prefix/bin/wayland-scanner
	@$(MESA_SHADERS_HOST)
	sudo -n touch $@

musl-root: $(MUSL_PREFIX_DONE)
root-prefix-gone:

# --- the glibc build root (doc/design-vm-guest-gpu.md) ----------------------
#
# The guest's native-context Mesa, the overlay, is a dynamic glibc build
# for the programs of a VM's root (decision 4), used only inside VMs:
# dom0 never loads or runs it.  It is built in a glibc Void root of its
# own, made as the musl root is, from MIRROR, so no library of the build
# host's is in it.  The root sits in the musl root, so each worker's is its
# own and goes with it.  Its package list is a stamp, and when the list
# changes the root is made again from empty, never installed over: each
# root is one day of the mirror (decision 11).  A changed MIRROR alone
# does not.  Its glibc, the overlay's ABI floor, is pinned by version: a
# mirror that no longer serves the pin fails the root, the error naming
# what it serves, and a root whose glibc is not the pin is refused.  The
# other packages are the mirror's of that day, written down in the
# manifest, and their files kept in the cache; both are beside the root,
# outside it, so they outlive it when it is made again.  What is built in
# it depends on its package database, and is built again when that
# changes.  In it, mk/agent.mk builds libdrm alone from its pin, static,
# into the tree's prefix there, GLIBCPREFIX.
GLIBCROOT = $(MUSLROOT)/glibc-root
GLIBC_NEW = $(GLIBCROOT).new
GLIBC_ARCH = x86_64
GLIBC_REPOS = -R $(MIRROR)
GLIBC_BD = /glibcbuild
# The tree's own there, as in the musl root (MUSL_TBD, MUSL_PBD): its
# libdrm, its overlay and its compositor, never another tree's.
GLIBC_TBD = $(GLIBC_BD)/tree$(CURDIR)
GLIBC_PBD = $(GLIBC_TBD)/prefix
GLIBCPREFIX = $(GLIBCROOT)$(GLIBC_PBD)/dom0
GLIBC_ROOT_DONE = $(GLIBCROOT)/.root-done
GLIBC_PKGS_STAMP = $(GLIBCROOT)/.root-pkgs
# The glibc root's one library of the pins, built for the overlay.
GLIBC_LIB = libdrm
GLIBC_DRM = $(GLIBCPREFIX)/$(GLIBC_LIB).stamp
GLIBC_MANIFEST = $(GLIBCROOT).manifest
GLIBC_CACHE = $(GLIBCROOT).cache
GLIBC_PIN = glibc-2.41_1
# The pinned glibc, the toolchain, and what mk/agent.mk's tools check asks
# for; Mesa's build tools (CLC_PKGS) and the Python modules its build
# runs, as in the musl root; what the overlay's X11, Wayland and glvnd
# platforms build against, and the archive's tools; and what the
# compositor on NVIDIA's stack, the tree's scrotwmd built dynamic for
# glibc (gpu-fw), builds against: the libraries the guest root's
# wlroots0.20 brings, which it loads there.
GLIBC_PKGS = $(GLIBC_PIN) base-files base-devel bash bison coreutils curl \
	dash diffutils findutils grep gzip meson ninja patch pkgconf python3 \
	python3-Mako python3-packaging python3-yaml sed tar wayland-protocols \
	which xz $(CLC_PKGS) libX11-devel libxcb-devel libXext-devel \
	libXfixes-devel libXrandr-devel libXxf86vm-devel libxshmfence-devel \
	wayland-devel libglvnd-devel cpio zstd wlroots0.20-devel \
	libxkbcommon-devel pixman-devel libdrm-devel
# Refused when anything is mounted at or under $(1): a build running in
# the root, or a bind a killed chroot left, which a removal of the root
# would follow into the host.
# The kernel writes each mount point with its links resolved, so $(1) is
# resolved before it is compared: a MUSLROOT through a symlink must not
# hide a bind.
no_mounts = @r=$$(realpath -m -- '$(1)') && awk -v r="$$r" \
	'$$5 == r || index($$5, r "/") == 1 { \
	print $$5 " is mounted: a build runs in this root, wait for" \
	    " it; with none running, a killed build left it: unmount it" \
	    > "/dev/stderr"; bad = 1 } END { exit bad }' \
	/proc/self/mountinfo
$(GLIBC_PKGS_STAMP): glibc-pkgs-stamp
	$(call root_pkgs,$(GLIBCROOT),$(GLIBC_PKGS))
glibc-pkgs-stamp:

# The root is made in GLIBC_NEW and put in GLIBCROOT's place only when it
# is whole, so a pin the mirror does not serve leaves the old root as it
# was, without its stamp.  The pin is held to the mirror's signed index
# before anything is installed.  void_root writes the manifest of the
# root it made; a root refused after its install takes that manifest
# with it, and its copy in the kept manifests stays.
$(GLIBC_ROOT_DONE): $(GLIBC_PKGS_STAMP)
	sudo -n rm -f $@
	$(call no_mounts,$(GLIBCROOT))
	$(call no_mounts,$(GLIBC_NEW))
	sudo -n rm -rf --one-file-system $(GLIBC_NEW)
	sudo -n install -d $(GLIBC_NEW)/var/db/xbps/keys
	sudo -n cp /var/db/xbps/keys/*.plist $(GLIBC_NEW)/var/db/xbps/keys/
	sudo -n env XBPS_ARCH=$(GLIBC_ARCH) xbps-install -y -S -i \
	    -r $(GLIBC_NEW) $(GLIBC_REPOS)
	@v=$$(env XBPS_ARCH=$(GLIBC_ARCH) xbps-query -i -r $(GLIBC_NEW) \
	    -R --repository=$(MIRROR) -p pkgver glibc); \
	    [ "$$v" = '$(GLIBC_PIN)' ] || { echo "glibc-root: the mirror" \
	    "serves $${v:-no glibc}, not the pin $(GLIBC_PIN): move" \
	    "GLIBC_PIN" >&2; sudo -n rm -rf --one-file-system $(GLIBC_NEW); \
	    exit 1; }
	$(call void_root,$(GLIBC_NEW),$(GLIBC_ARCH),$(GLIBC_REPOS), \
	    $(GLIBC_PKGS),$(GLIBC_CACHE),$(GLIBC_MANIFEST))
	@v=$$(xbps-query -r $(GLIBC_NEW) -p pkgver glibc); \
	    echo "glibc-root: $$v from" \
	    "$$(xbps-query -r $(GLIBC_NEW) -p repository glibc)"; \
	    [ "$$v" = '$(GLIBC_PIN)' ] || { echo "glibc-root: its glibc is" \
	    "not the pin, $(GLIBC_PIN)" >&2; sudo -n rm -f $(GLIBC_MANIFEST); \
	    sudo -n rm -rf --one-file-system $(GLIBC_NEW); exit 1; }
	sudo -n cp $(GLIBC_PKGS_STAMP) $(GLIBC_NEW)/.root-pkgs
	$(call no_mounts,$(GLIBCROOT))
	sudo -n rm -rf --one-file-system $(GLIBCROOT)
	sudo -n mv $(GLIBC_NEW) $(GLIBCROOT)
	sudo -n touch $@

# The manifest (root_manifest), written by void_root and again when the
# package database changes, for the overlay to keep up.  It is a
# record: nothing checks the root against it but glibc-root-again.
$(GLIBC_MANIFEST): $(wildcard $(GLIBCROOT)/var/db/xbps/pkgdb-*.plist) \
    | $(GLIBC_ROOT_DONE)
	$(call root_manifest,$(GLIBCROOT),$@)

glibc-root-again: $(GLIBC_MANIFEST)
	$(call root_again,$(GLIBCROOT),$(GLIBC_ARCH),$(GLIBC_MANIFEST), \
	    $(GLIBC_CACHE),$(GLIBC_PKGS))

# The glibc root from one mirror, the musl root's (musl-root-mirror).
glibc-root-mirror: musl-root-mirror | $(GLIBC_ROOT_DONE)
	@m=$$($(call root_base,$(MUSLROOT),$(MUSL_REPO_DIRS))) && \
	    b=$$($(call root_base,$(GLIBCROOT),)) && [ "$$b" = "$$m" ] || { \
	    [ -z "$$b" ] || echo "glibc-root: made from $$b, the musl root" \
	    "from $$m" >&2; echo "glibc-root: make it again from empty," \
	    "from the musl root's mirror: sudo rm $(GLIBC_ROOT_DONE), then" \
	    "make glibc-root MIRROR=$${m:-<the musl root's>}" >&2; exit 1; }; \
	$(call mirror_other,glibc-root)

# The CLC tools' versions (mk/agent.mk's clc-host: llvm, clang,
# llvmspirv, spirvtools, libclc, glslang) and pkgs, each CLC_PKGS
# package's pkgver, read from the root's package database on the host
# (no root has xbps), so a new revision at the same upstream version
# counts too.  Each root's line is asked of that root, in a chroot of
# its own: no root's tool runs in the other, and the musl root is never
# bound into the glibc root.  Both are written to the log, and the
# glibc root's must be the musl root's before anything is built for the
# overlay (decision 12): the same tool is the same source, recipe and
# packages in each root, its output held to the static build's digests.
# Roots made on other days of the mirror differ here, each field that
# differs named with its two values, not later as a digest.  A root
# that does not answer is said to, apart from a difference.
clc_pkgver = $(shell l=; for p in $(CLC_PKGS); do \
	v=$$(xbps-query -r $(1) -p pkgver $$p 2>/dev/null); \
	[ -n "$$v" ] || exit 0; l=$$l$${l:+,}$$v; done; printf '%s' "$$l")
clc_host = $(call root_chroot,$(1),make -s -f mk/agent.mk \
	BUILDDIR=$(2) DL=/dl ONLY_PINS=mesa CLC_PKGVER=$(call clc_pkgver,$(1)) \
	clc-host,$(3))
# The two lines, $$m the musl root's and $$g the glibc root's, written
# out; then a field with no value in either is refused, naming it, and
# so is each field whose value is not the other root's, with both
# values, package by package for pkgs.
CLC_CMP = echo "glibc-root: CLC tools, the musl root's:  $$m"; \
	echo "glibc-root: CLC tools, the glibc root's: $$g"; \
	printf '%s\n%s\n' "$$m" "$$g" | awk '{ for (i = 1; i <= NF; i++) { \
	k = $$i; sub(/=.*/, "", k); if (!(k in seen)) { seen[k]; \
	key[++n] = k } val[NR, k] = substr($$i, length(k) + 2) } } \
	END { for (i = 1; i <= n; i++) { k = key[i]; a = val[1, k]; \
	b = val[2, k]; if (a == "" || b == "") { printf "glibc-root: %s:" \
	" none in the %s root (CLC_PKGS)\n", k, a == "" ? "musl" : \
	"glibc" > "/dev/stderr"; bad = 1; continue } if (a == b) continue; \
	na = split(a, x, ","); nb = split(b, y, ","); \
	for (j = 1; j <= na || j <= nb; j++) if (x[j] != y[j]) \
	printf "glibc-root: %s: the musl root\047s %s, the glibc" \
	" root\047s %s\n", k, x[j], y[j] > "/dev/stderr"; bad = 1 } \
	if (!n) print "glibc-root: no CLC tools\047 line" > "/dev/stderr"; \
	exit bad || !n }'
# The CLC packages MIRROR serves for XBPS_ARCH $(1) from the
# repositories $(2), each CLC_PKGS package's pkgver joined as
# clc_pkgver joins a root's: read from the mirror's index in memory
# (-M), no other repository (-i), and empty when one is not served.
clc_served = l=; for p in $(CLC_PKGS); do v=$$(env XBPS_ARCH=$(1) \
	xbps-query -i -M $(2) -R -p pkgver $$p 2>/dev/null) && \
	[ -n "$$v" ] || { l=; break; }; l=$$l$${l:+,}$$v; done; \
	printf '%s' "$$l"
# When the two lines differ: the root whose pkgs are not what MIRROR
# serves for its arch, each named with how to make it again from
# MIRROR; or, both roots' pkgs MIRROR's, that MIRROR serves the two
# arches other packages, or, when it serves both the same, that the
# tools differ in the fields CLC_CMP named, packages the same; or, when
# MIRROR, given or the default, serves none of them, that no root can be
# held to it.
CLC_WHICH = ms= gs= n=; mp=$${m\#\#*pkgs=}; mp=$${mp%% *}; \
	gp=$${g\#\#*pkgs=}; gp=$${gp%% *}; \
	ms=$$($(call clc_served,$(MUSL_ARCH),$(foreach d,$(MUSL_REPO_DIRS), \
	    --repository=$(MIRROR)$(d)))); \
	gs=$$($(call clc_served,$(GLIBC_ARCH),--repository=$(MIRROR))); \
	[ -n "$$ms" ] && [ -n "$$gs" ] || echo "glibc-root: MIRROR" \
	    "($(MIRROR)) does not serve each of CLC_PKGS for both arches:" \
	    "no root can be held to it" >&2; \
	[ -z "$$ms" ] || [ "$$mp" = "$$ms" ] || { n=1; echo "glibc-root:" \
	    "the musl root's CLC packages are not MIRROR's ($(MIRROR):" \
	    "$$ms): make it again from empty, from MIRROR (remove" \
	    "$(MUSLROOT) as root, its glibc root with it, then make" \
	    "musl-root MIRROR=$(MIRROR))" >&2; }; \
	[ -z "$$gs" ] || [ "$$gp" = "$$gs" ] || { n=1; echo "glibc-root:" \
	    "the glibc root's CLC packages are not MIRROR's ($(MIRROR):" \
	    "$$gs): make it from MIRROR again (sudo rm $(GLIBC_ROOT_DONE)," \
	    "then make glibc-root MIRROR=$(MIRROR))" >&2; }; \
	if [ -n "$$n" ] || [ -z "$$ms" ] || [ -z "$$gs" ]; then :; \
	elif [ "$$ms" != "$$gs" ]; then echo "glibc-root: both roots are" \
	    "MIRROR's ($(MIRROR)), which serves the two arches other CLC" \
	    "packages: no root made again mends it" >&2; \
	else echo "glibc-root: both roots hold MIRROR's CLC packages" \
	    "($(MIRROR)), the same for both arches: the tools differ in" \
	    "the fields above, which no root made again mends" >&2; fi; \
	echo "glibc-root: mesa-shaders.sha256 is the static build's, never" \
	    "moved for the overlay" >&2
CLC_CHECK = $(CLC_CMP) || { $(CLC_WHICH); exit 1; }
# The glibc root's line, written only when it changes, after each check:
# the check runs on every make, so a musl root made again is held to
# the glibc root's at once.  libdrm uses no CLC tool, and only waits
# for the check; the overlay is built again when the line moves.
CLC_SAME = $(GLIBCROOT).clc-host
$(CLC_SAME): clc-same-stamp | $(MUSL_ROOT_DONE) $(GLIBC_ROOT_DONE) \
    glibc-root-mirror
	@m=$$($(call clc_host,$(MUSLROOT),$(MUSL_PBD),$(MUSL_TBD))) || { echo \
	    "glibc-root: the musl root gave no CLC tools' line" >&2; \
	    exit 1; }; \
	g=$$($(call clc_host,$(GLIBCROOT),$(GLIBC_PBD),$(GLIBC_TBD))) || { echo \
	    "glibc-root: the glibc root gave no CLC tools' line" >&2; \
	    exit 1; }; \
	$(CLC_CHECK); \
	printf '%s\n' "$$g" | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' "$$g" | sudo -n tee $@ >/dev/null
clc-same-stamp:

# libdrm's stamp is removed first: mk/agent.mk keeps it while its pin and
# options hold, and a changed root must build it again.  Its files gone
# from the prefix, its stamp is made again, as the musl root's is.
GLIBC_AGENT = make -f mk/agent.mk BUILDDIR=$(GLIBC_PBD) DL=/dl \
	ONLY_PINS=$(GLIBC_LIB) \
	$(GLIBC_PBD)/dom0/$(GLIBC_LIB).stamp
GLIBC_PREFIX_GONE := $(call prefix_gone,$(GLIBCPREFIX),$(GLIBC_LIB))
$(GLIBC_DRM): $(GLIBC_ROOT_DONE) $(GLIBC_MANIFEST) mk/agent.mk \
    bin/swm-wl/upstream $(if $(GLIBC_PREFIX_GONE),root-prefix-gone) \
    | $(CLC_SAME)
	sudo -n rm -f $@
	$(dl_fetch)
	$(call root_build,$(GLIBCROOT),$(GLIBC_AGENT),$(GLIBC_TBD))
	test -s $(GLIBCPREFIX)/prefix/lib/libdrm.a

glibc-root: $(GLIBC_DRM)

# --- the overlay (doc/design-vm-guest-gpu.md) -------------------------------
#
# The guest's native-context Mesa for its programs: built in the glibc
# root (mk/agent.mk's nctx-mesa), with the root's manifest copied in
# first, so the overlay and the manifest of the root that built it come
# out together.  The archive is listed before it is signed
# (swmtool kernel-verify -c), then put beside the kernel blobs with that
# manifest, each with its own line in the signed index, as a blob is:
# swmtool kernel-verify checks both from the index.  dom0 only carries them:
# it never loads or runs the overlay (decision 4).
NCTX_VER = $(shell awk '$$1 == "mesa" { print $$2 }' bin/swm-wl/upstream)
NCTX_OUT = $(GLIBCPREFIX)/nctx-mesa
NCTX_DONE = $(NCTX_OUT)/.stamp
NCTX_CPIO = nctx-mesa-$(NCTX_VER).cpio.zst
NCTX_MAN = nctx-mesa-$(NCTX_VER).manifest
NCTX_AGENT = make -f mk/agent.mk BUILDDIR=$(GLIBC_PBD) DL=/dl \
	ONLY_PINS="$(GLIBC_LIB) mesa" \
	CLC_PKGVER=$(call clc_pkgver,$(GLIBCROOT)) nctx-mesa
$(NCTX_DONE): $(GLIBC_DRM) $(GLIBC_MANIFEST) $(CLC_SAME) mk/agent.mk \
    bin/swm-wl/upstream bin/swm-wl/mesa.patch bin/swm-wl/mesa-shaders.sha256 \
    bin/swm-wl/nctx-mesa.needed bin/swm-wl/nctx-mesa.symvers \
    bin/swm-wl/nctx-mesa.shaders
	$(dl_fetch)
	sudo -n install -m 0644 $(GLIBC_MANIFEST) \
	    $(GLIBCPREFIX)/glibc-root.manifest
	$(call root_build,$(GLIBCROOT),$(NCTX_AGENT),$(GLIBC_TBD))
	test -s $(NCTX_OUT)/$(NCTX_CPIO)
	cmp -s $(GLIBC_MANIFEST) $(NCTX_OUT)/$(NCTX_MAN)
	sudo -n touch $@

# The archive and the manifest beside the blobs, copied only when their
# bytes change, and their lines.
$(KOUT)/.indexed-nctx-mesa: $(NCTX_DONE) $(KVERIFY_SRCS) \
    $(KPIN) | $(SWMTOOL_BIN)
	rm -f $@
	$(KVERIFY) -c $(NCTX_OUT)/$(NCTX_CPIO)
	mkdir -p $(KOUT)
	for f in $(NCTX_CPIO) $(NCTX_MAN); do cmp -s $(NCTX_OUT)/$$f \
	    $(KOUT)/$$f || cp $(NCTX_OUT)/$$f $(KOUT)/$$f || exit 1; done
	$(call index_line,nctx-mesa,$(NCTX_VER),$(KOUT)/$(NCTX_CPIO))
	$(call index_line,nctx-mesa-manifest,$(NCTX_VER),$(KOUT)/$(NCTX_MAN))
	$(kindex_lock) && $(KVERIFY) nctx-mesa $(KOUT) && \
	    $(KVERIFY) nctx-mesa-manifest $(KOUT)
	@echo "nctx-mesa: $(NCTX_CPIO) $$(wc -c < $(KOUT)/$(NCTX_CPIO))" \
	    "bytes, sha256 $$(sha256sum < $(KOUT)/$(NCTX_CPIO) | cut -c1-64)"
	@echo "nctx-mesa: $(NCTX_MAN) sha256" \
	    "$$(sha256sum < $(KOUT)/$(NCTX_MAN) | cut -c1-64)"
	touch $@

nctx-mesa: $(KOUT)/.indexed-nctx-mesa
.PHONY: nctx-mesa

# --- the GSP firmware (doc/design-vfio-copyout.md) --------------------------
#
# NVIDIA's GSP firmware for a VM with a whole GPU, the files of Void's
# nonfree nvidia-firmware at the graft's version (kernel/nvidia/upstream),
# never another: the package is fetched from MIRROR's nonfree (the
# mirror is the builder's to name, and xbps checks its signature with
# the host's keys, as the bar font is), and refused unless its version
# is the graft's.  One archive a chip family (GPUFW_FAMS; decision 7 of
# doc/design-gpu-compute.md): gsp_<family>.bin alone, packed as
# lib/firmware/nvidia/<version>/, the directories above it first, root's,
# 0644 and 0755, every time the epoch, in name order, uncompressed in a
# newc archive that zstd packs; listed as swmtool kernel-verify lists a
# gpu-fw archive before it is signed, then put beside the kernel blobs
# with its line, gpu-fw-<family>, in the signed index; a box's store
# takes the one its card's row names (installer/kernels.c).  Beside the
# firmware in each the compositor on
# NVIDIA's stack, gpu-compositor/scrotwmd, and the compute proof,
# gpu-compositor/gpu-probe (below).  dom0 only carries
# them: the launcher gives the archive to a VM with a whole GPU alone
# (lib/libsession, -i).
GPUFW_DIR = $(BUILDDIR)/gpu-fw
GPUFW_XBPS = $(GPUFW_DIR)/nvidia-firmware-$(NVVER).xbps
# The families NVIDIA's driver loads a GSP file for (nv-firmware.h):
# ga10x for Ampere, Ada, Hopper and Blackwell; tu10x for Turing and GA100.
GPUFW_FAMS = ga10x tu10x
gpufw_cpio = gpu-fw-$(1)-$(NVVER).cpio.zst
GPUFW_CPIO = $(call gpufw_cpio,ga10x)
$(GPUFW_DIR)/mirror: gpu-fw-stamp
	@mkdir -p $(@D)
	@printf '%s\n' '$(MIRROR)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(MIRROR)' > $@
gpu-fw-stamp:
$(GPUFW_XBPS): $(GPUFW_DIR)/mirror kernel/nvidia/upstream
	rm -rf $(GPUFW_DIR)/root $(GPUFW_DIR)/pkgs
	install -d $(GPUFW_DIR)/root/var/db/xbps/keys
	cp /var/db/xbps/keys/*.plist $(GPUFW_DIR)/root/var/db/xbps/keys/
	XBPS_ARCH=x86_64 xbps-install -y -S -i -r $(GPUFW_DIR)/root \
	    -c $(GPUFW_DIR)/pkgs -D -R $(MIRROR)/nonfree nvidia-firmware \
	    >/dev/null
	@set -- $(GPUFW_DIR)/pkgs/nvidia-firmware-$(NVVER)_*.x86_64.xbps; \
	    [ $$# -eq 1 ] && [ -f "$$1" ] || { echo "gpu-fw: $(MIRROR)/nonfree" \
	    "has no nvidia-firmware $(NVVER) (kernel/nvidia/upstream):" \
	    "$$(ls $(GPUFW_DIR)/pkgs)" >&2; exit 1; }; mv "$$1" $@
	touch $@
	rm -rf $(GPUFW_DIR)/root $(GPUFW_DIR)/pkgs

# The compositor on NVIDIA's stack: the tree's
# scrotwmd, built dynamic for glibc in the glibc root, where the
# libraries it builds against are the guest root's packages; its make
# decides what to redo, so this runs each time.  The archive carries it
# stripped, as gpu-compositor/scrotwmd; PID 1 runs it with fexecve
# (bin/scrotwmd/guest_nv.h), its ld.so and libraries the root's.  And
# beside it the compute proof, gpu-probe, built the same way and run
# the same way, as the session's user (doc/design-gpu-compute.md,
# decision 4).
GPUCOMP_BD = $(GLIBC_TBD)/compositor
GPUCOMP = $(GLIBCROOT)$(GPUCOMP_BD)/bin/scrotwmd/scrotwmd
GPUPROBE = $(GLIBCROOT)$(GPUCOMP_BD)/bin/gpu-probe/gpu-probe
gpu-compositor: $(GLIBC_ROOT_DONE)
	$(call root_build,$(GLIBCROOT),make BUILDDIR=$(GPUCOMP_BD) \
	    scrotwmd gpu-probe,$(GLIBC_TBD))
	test -x $(GPUCOMP) && test -x $(GPUPROBE)
	mkdir -p $(GPUFW_DIR)
	cmp -s $(GPUCOMP) $(GPUFW_DIR)/scrotwmd || \
	    cp $(GPUCOMP) $(GPUFW_DIR)/scrotwmd
	cmp -s $(GPUPROBE) $(GPUFW_DIR)/gpu-probe || \
	    cp $(GPUPROBE) $(GPUFW_DIR)/gpu-probe
$(GPUFW_DIR)/scrotwmd $(GPUFW_DIR)/gpu-probe: gpu-compositor ;
.PHONY: gpu-compositor

$(KOUT)/.indexed-gpu-fw: $(GPUFW_XBPS) $(GPUFW_DIR)/scrotwmd \
    $(GPUFW_DIR)/gpu-probe $(KVERIFY_SRCS) \
    $(KPIN) | $(SWMTOOL_BIN)
	rm -rf $@ $(GPUFW_DIR)/tree $(GPUFW_DIR)/x
	mkdir -p $(GPUFW_DIR)/x
	zstd -dcq $(GPUFW_XBPS) | tar -C $(GPUFW_DIR)/x -xf - \
	    ./usr/lib/firmware/nvidia/$(NVVER)
	@cd $(GPUFW_DIR)/x/usr/lib/firmware/nvidia/$(NVVER) && \
	    [ -z "$$(find . ! -type d ! -name 'gsp_*.bin')" ] && \
	    [ -z "$$(find . -name 'gsp_*.bin' ! -type f)" ] && \
	    [ "$$(find . -name 'gsp_*.bin' | LC_ALL=C sort | tr '\n' ' ')" = \
	    "$$(for f in $(GPUFW_FAMS); do echo ./gsp_$$f.bin; done | \
	    LC_ALL=C sort | tr '\n' ' ')" ] || { echo "gpu-fw:" \
	    "nvidia-firmware $(NVVER) is not gsp_<family>.bin for" \
	    "$(GPUFW_FAMS) alone: $$(ls)" >&2; exit 1; }
	mkdir -p $(KOUT)
	@for f in $(GPUFW_FAMS); do \
	    t=$(GPUFW_DIR)/tree/$$f; c=gpu-fw-$$f-$(NVVER).cpio.zst; \
	    mkdir -p $$t/lib/firmware/nvidia/$(NVVER) && \
	    cp $(GPUFW_DIR)/x/usr/lib/firmware/nvidia/$(NVVER)/gsp_$$f.bin \
	    $$t/lib/firmware/nvidia/$(NVVER)/ && \
	    install -D -m 0755 $(GPUFW_DIR)/scrotwmd \
	    $$t/gpu-compositor/scrotwmd && \
	    install -D -m 0755 $(GPUFW_DIR)/gpu-probe \
	    $$t/gpu-compositor/gpu-probe && \
	    strip --strip-all $$t/gpu-compositor/scrotwmd \
	    $$t/gpu-compositor/gpu-probe && \
	    find $$t -type d -exec chmod 0755 {} + && \
	    find $$t/lib -type f -exec chmod 0644 {} + && \
	    find $$t -exec touch -h -d @0 {} + && \
	    (cd $$t && find gpu-compositor lib -print | LC_ALL=C sort | \
	    cpio -o -H newc -R 0:0 --reproducible --quiet | zstd -19 -q -T1 \
	    > $(GPUFW_DIR)/$$c) && \
	    $(KVERIFY) -c $(GPUFW_DIR)/$$c gpu-fw && \
	    { cmp -s $(GPUFW_DIR)/$$c $(KOUT)/$$c || \
	    cp $(GPUFW_DIR)/$$c $(KOUT)/$$c; } && \
	    $(call index_line,gpu-fw-$$f,$(NVVER),$(KOUT)/$$c) && \
	    $(KVERIFY) gpu-fw-$$f $(KOUT) && \
	    echo "gpu-fw-$$f: $$c $$(wc -c < $(KOUT)/$$c) bytes, sha256" \
	    "$$(sha256sum < $(KOUT)/$$c | cut -c1-64)" || exit 1; done
	rm -rf $(GPUFW_DIR)/tree $(GPUFW_DIR)/x
	touch $@

gpu-fw: $(KOUT)/.indexed-gpu-fw
.PHONY: gpu-fw gpu-fw-stamp

# The rendering-only archive of the measure (doc/design-vfio-copyout.md,
# "The measure"): the gpu-fw archive with the compositor's test build that
# reads no frame (scrotwmd-noread) as gpu-compositor/scrotwmd, given as -i
# by regress/vfio_start.sh's INITRD.  A test build: never indexed, signed
# or shipped.
GPUFW_NOREAD = $(GPUFW_DIR)/gpu-fw-noread-$(NVVER).cpio.zst
$(GPUFW_NOREAD): $(KOUT)/.indexed-gpu-fw gpu-compositor
	rm -rf $(GPUFW_DIR)/noread
	mkdir -p $(GPUFW_DIR)/noread
	cd $(GPUFW_DIR)/noread && zstd -dcq $(KOUT)/$(GPUFW_CPIO) | \
	    cpio -id --quiet
	install -m 0755 $(GLIBCROOT)$(GPUCOMP_BD)/bin/scrotwmd/scrotwmd-noread \
	    $(GPUFW_DIR)/noread/gpu-compositor/scrotwmd
	strip --strip-all $(GPUFW_DIR)/noread/gpu-compositor/scrotwmd
	cd $(GPUFW_DIR)/noread && find gpu-compositor lib -print | \
	    LC_ALL=C sort | cpio -o -H newc -R 0:0 --quiet | zstd -3 -q > $@
	rm -rf $(GPUFW_DIR)/noread
gpu-fw-noread: $(GPUFW_NOREAD)
.PHONY: gpu-fw-noread

# What each static binary of the one Mesa build links: the agent iris,
# zink and the Venus driver; vmm-gfx none of zink or the Venus driver
# (swm-wl links no Mesa at all, B1); none a vtest socket client,
# RenderDoc or a Vulkan loader
# (mk/mesa-links.mk, doc/design-vm-guest-gpu.md), held against
# zink's archives, from the build tree, and the Venus driver's.
include $(CURDIR)/mk/mesa-links.mk
MESA_LINKS = $(call mesa_links,$(1),$(2), \
	$(MESA_BUILD)/src/gallium/drivers/zink/libzink.a \
	$(MESA_BUILD)/src/gallium/winsys/zink/drm/libzinkwinsys.a, \
	$(MUSLPREFIX)/prefix/lib/libvulkan_virtio.a)

# The guest agent, in the root against the dom0 prefix: the same wlroots,
# Mesa and pins as swm-wl, one static Mesa build for both.  Its checks
# are the dom0's that apply to a guest's PID 1: fully static and W^X,
# no LLVM, nothing it could load, a bound on what runs before main, and
# none of swm-screen's own symbols: swm_iris_read_async turns implicit
# sync off in the screen alone, and the agent's clients' buffers keep
# implicit sync; and the guest's own Mesa, zink and the Venus driver, with none
# of anv (mk/mesa-links.mk).  Its size printed.  Then split, out of the
# root, into the stripped agent and its symbols, each replaced only when
# its bytes change: an unchanged agent is an unchanged initramfs; the
# stripped agent held to its bound.  It is this tree's (MUSL_TBD), from
# this tree's sources, and linked again after each prefix build: the
# link, inside, takes the prefix's stamp, not its archives' times, which
# meson's install keeps from the build, older than an agent linked
# before the install (bin/scrotwmd/Makefile).  "Nothing it could load":
# no dlopen, and no name of a library Mesa loads, but the two of the
# five files PID 1 binds over the root's Mesa for the root's programs
# (guest_mesa.c), each whole, which it names to bind, never to load.
AGENT_BOUND = gbm/dri_gbm\.so|dri/libdril_dri\.so
MUSL_AGENT_FULL = $(MUSLTREE)/agent/scrotwmd.full
# swm-screen, the screen role's link, made and checked by the same build.
MUSL_SCREEN_FULL = $(MUSLTREE)/agent/swm-screen.full
AGENT_SRCS := Makefile bin/swm-wl/wlr-layer-shell-unstable-v1.xml mk/part.mk \
	mk/cc.mk \
	regress/test_vdrm.c regress/test_egl_name.c \
	$(shell find bin/scrotwmd bin/swm-wl/wl_clip.[ch] bin/swm-wl/wl_log.[ch] \
	bin/swm-wl/wl_menu.[ch] kernel \
	lib/libbus lib/libcompat lib/libsession -maxdepth 1 -type f \
	\( -name '*.[ch]' -o -name Makefile \))
AGENT_BUILD = for l in libcompat libbus; do \
		make -C lib/$$l BUILDDIR=$(MUSL_TBD); \
	done; \
	make -C bin/scrotwmd static $(MUSL_DOM0)
# What runs before main in the guest's PID 1, as dom0's: Mesa's and
# libstdc++'s constructors, 158 with Mesa 26.2.3, zink and the Venus
# driver adding none.  Its own bound: a new constructor in the agent is
# read before this number moves.
AGENT_INIT_MAX = 158
# The stripped agent's bytes: 40227224 with the full Mesa (iris, zink,
# the Venus driver), and a tenth more.  It is every VM's initramfs, the
# net VM's too: a growth past it is read before the number moves.
AGENT_SIZE_MAX = 44249946
AGENT_CHECKS = $(call dom0_static,$(MUSL_AGENT_FULL),scrotwmd) && \
	{ nm $(MUSL_AGENT_FULL) | grep -q ' T main$$' || \
	    { echo "nm cannot read scrotwmd's symbols" >&2; exit 1; }; } && \
	{ nm $(MUSL_AGENT_FULL) | grep -qE ' [Tt] iris_screen_create$$' && \
	    nm $(MUSL_AGENT_FULL) | grep -qE ' [Tt] gbmint_get_backend$$' || \
	    { echo "scrotwmd has not Mesa's iris or GBM built in" >&2; \
	    exit 1; }; } && \
	for f in init settype destroy; do nm $(MUSL_AGENT_FULL) | \
	    grep -qE " [Tt] pthread_mutexattr_$$f$$" || \
	    { echo "scrotwmd: Mesa's weak pthread_mutexattr_$$f is null" \
	    >&2; exit 1; }; done && \
	{ ! nm $(MUSL_AGENT_FULL) | grep -qiE 'llvm|clang' || \
	    { echo "scrotwmd has LLVM or clang in it" >&2; exit 1; }; } && \
	{ ! nm $(MUSL_AGENT_FULL) | grep -qE ' [TtWw] _*dlopen$$' && \
	    ! strings -a $(MUSL_AGENT_FULL) | \
	    grep -E '_gbm\.so|_dri\.so|libgallium[^ ]*\.so' | \
	    grep -qvxE '$(AGENT_BOUND)' || \
	    { echo "scrotwmd can load a library" >&2; exit 1; }; } && \
	{ ! nm $(MUSL_AGENT_FULL) | grep -q ' swm_iris_read_async$$' || \
	    { echo "scrotwmd defines swm_iris_read_async: swm-screen's" \
	    "alone" >&2; exit 1; }; } && \
	{ ! nm $(MUSL_AGENT_FULL) | \
	    grep -qE ' [Tt] wlr_export_dmabuf_manager_v1_create$$' || \
	    { echo "scrotwmd offers export-dmabuf: a capture would read a" \
	    "buffer the screen holds (decision 18)" >&2; exit 1; }; } && \
	{ ! nm $(MUSL_AGENT_FULL) | grep -q ' gfxvm_agent_swap$$' || \
	    { echo "scrotwmd is the swap agent, a test's (GFXVM_SWAP)" >&2; \
	    exit 1; }; } && \
	{ readelf -h $(MUSL_AGENT_FULL) | grep -q 'Type: *DYN' || \
	    { echo "scrotwmd is not position independent" >&2; exit 1; }; } && \
	n=$$(readelf -SW $(MUSL_AGENT_FULL) | awk '$$2 == ".init_array" \
	    { print int(strtonum("0x" $$6) / 8) }') && \
	echo "scrotwmd: $$n constructors before main" && \
	{ [ -n "$$n" ] && [ "$$n" -le $(AGENT_INIT_MAX) ] || \
	    { echo "scrotwmd runs $$n constructors before main, more than" \
	    "$(AGENT_INIT_MAX) (AGENT_INIT_MAX): read what is new" >&2; \
	    exit 1; }; } && \
	$(call MESA_LINKS,scrotwmd,$(MUSL_AGENT_FULL))
$(MUSL_AGENT_FULL): $(MUSL_PREFIX_DONE) $(AGENT_SRCS) mk/mesa-links.mk
	$(call musl_chroot,$(AGENT_BUILD))
	@( $(AGENT_CHECKS) ) || { sudo -n rm -f $@; exit 1; }
	sudo -n chmod 0755 $@
	sudo -n touch $@
	@size $@ | sed 1d | { read t d b rest; echo "scrotwmd: $$(wc -c \
	    < $@) bytes, text $$t data $$d bss $$b"; }
$(MUSL_SCREEN_FULL): $(MUSL_AGENT_FULL)
	@[ -s $@ ] || { echo "agent: no $@ beside the agent" >&2; exit 1; }
# swm-screen stripped, as the agent is: the screen image's /init.
$(BUILDDIR)/agent/swm-screen: $(MUSL_SCREEN_FULL)
	mkdir -p $(@D)
	objcopy --strip-all $< $@.tmp
	if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi
$(BUILDDIR)/agent/scrotwmd: $(MUSL_AGENT_FULL)
	mkdir -p $(@D)
	objcopy --only-keep-debug $< $@.debug.tmp
	objcopy --strip-all $< $@.tmp
	for f in $@.debug $@; do \
		if cmp -s $$f.tmp $$f; then rm -f $$f.tmp; \
		else mv $$f.tmp $$f; fi; \
	done
	@[ -s $@ ] && [ -s $@.debug ] || \
	    { echo "agent: the agent or its symbols did not survive the split" \
	    >&2; exit 1; }
	@n=$$(wc -c < $@); [ "$$n" -le $(AGENT_SIZE_MAX) ] || \
	    { rm -f $@; echo "agent: $$n bytes stripped, more than" \
	    "$(AGENT_SIZE_MAX) (AGENT_SIZE_MAX): read what is new" >&2; \
	    exit 1; }
	@touch $@
	@echo "agent: $@, $$(wc -c < $@) bytes, static; symbols in $@.debug"

# The hostile agent of check-vm's gfx VM leg 9 (regress/test_vm_gfxvm.sh;
# doc/design-gfx-vm.md): the agent's objects with gfxvm_agent.c
# built again with GFXVM_SWAP, stripped.  A test's: no image takes it,
# and the shipped agent is held to lack it (AGENT_CHECKS).
MUSL_AGENT_SWAP = $(MUSLTREE)/agent/scrotwmd-swap.full
AGENT_SWAP_BUILD = make -C bin/scrotwmd static-swap $(MUSL_DOM0)
$(MUSL_AGENT_SWAP): $(MUSL_AGENT_FULL)
	$(call musl_chroot,$(AGENT_SWAP_BUILD))
	@nm $@ | grep -q ' gfxvm_agent_swap$$' || { sudo -n rm -f $@; \
	    echo "agent-swap: $@ has no swap" >&2; exit 1; }
$(BUILDDIR)/agent/scrotwmd-swap: $(MUSL_AGENT_SWAP)
	mkdir -p $(@D)
	objcopy --strip-all $< $@
agent-swap: $(BUILDDIR)/agent/scrotwmd-swap

# The swmtool the build ships, the media's and the release's (the
# worlds' repo, rescue's): one static binary that runs wherever it is
# copied, no library beside it.  Linked in the musl root, crypt(3) in
# musl's libc, its libkeys the root's; it needs no prefix.  The root
# sees this tree read-only at /scrotwmos, the host kernel's build in it
# (the device table, which it must have), but not the key directory: the keys
# release.mk reads from it here are given to the make inside, which
# keeps its own stamp of them and relinks only what changed.  The host
# kernel is built first: its modules.builtin.modinfo is the device table.
# Held to a dom0 binary's checks (static, W^X), then copied out when its
# bytes change.
include lib/libkeys/release.mk
# A goal that signs a kernel names its key: no default signs one.
ifneq ($(filter kernel kernel-host kernel-installer nctx-mesa gpu-fw pkg, \
    $(MAKECMDGOALS)),)
ifeq ($(KERNEL_KEY),)
$(error $(KERNEL_NOKEY))
endif
endif
SWMTOOL_STATIC = $(BUILDDIR)/static/swmtool
MUSL_SWMTOOL = $(MUSLTREE)/installer/swmtool
SWMTOOL_BUILD = make -C lib/libkeys BUILDDIR=$(MUSL_TBD); \
	make -C installer BUILDDIR=$(MUSL_TBD) LDFLAGS=-static-pie \
	    FWMAP_KOBJ=/scrotwmos$(patsubst $(CURDIR)%,%,$(KOBJ))/host \
	    FWMAP_NETVM=/scrotwmos$(patsubst $(CURDIR)%,%,$(KOBJ))/netvm \
	    RELEASE_KEY=$(RELEASE_KEY) RELEASE_PK="$(RELEASE_PK)" \
	    INSTALLER_PK="$(INSTALLER_PK)" KERNEL_PK="$(KERNEL_PK)" \
	    RELEASE_PK_NOTREL=$(RELEASE_PK_NOTREL)
$(SWMTOOL_STATIC): FORCE | musl-root-mirror \
    $(KOBJ)/host/arch/$(KARCH)/boot/$(KIMAGE) \
    $(KOBJ)/netvm/arch/$(KARCH)/boot/$(KIMAGE)
	@case '$(KOBJ)' in $(CURDIR)/*) ;; *) echo "swmtool-static: the" \
	    "root sees no $(KOBJ), not in this tree" >&2; exit 1 ;; esac
	$(call musl_chroot,$(SWMTOOL_BUILD))
	@( $(call dom0_static,$(MUSL_SWMTOOL),swmtool) ) || \
	    { sudo -n rm -f $(MUSL_SWMTOOL); exit 1; }
	mkdir -p $(dir $(SWMTOOL_STATIC))
	cp $(MUSL_SWMTOOL) $(SWMTOOL_STATIC).tmp
	if cmp -s $(SWMTOOL_STATIC).tmp $(SWMTOOL_STATIC); then \
		rm -f $(SWMTOOL_STATIC).tmp; \
	else mv $(SWMTOOL_STATIC).tmp $(SWMTOOL_STATIC); fi
swmtool-static: $(SWMTOOL_STATIC)

# The static swm-wl and swm-vmm, from the sources the host kernel holds the
# package to: the C, the Makefiles, the protocol XML the headers are made
# from, ge25519_base.data (mod_ge25519.c includes it), and this Makefile.
# DOM0_DHCP: 1 (the default) builds the dom0 DHCP client in
# (lib/libsession/net_dhcp.c), 0 stubs it; its stamp rebuilds them when it
# changes.  Each sub-make keeps its own objects and redoes only what
# changed (their -MMD, the flags' stamp, swm-wl and vmm-gfx relinked on
# the prefix's stamp).  The TEST dom0's swm-wl (MUSL_WL_TEST) builds its
# crash key in (SWM_TEST_CRASH), the crash proof's, and qemu's e1000e row
# (GPU_TEST_NIC), the appliance proofs' network and check-vm-switch's; a
# real release's swm-wl has neither.  The two flags are main.o's and
# libsession's gpu.o's alone: the TEST tree holds libsession and swm-wl,
# and links the tree's other libraries; swm-vmm takes neither, and is
# the tree's.  A TEST release (RELEASE_KEY=test) packs the TEST swm-wl;
# a suite boots the one it names.  The chroot has no wayland-scanner on
# PATH; the prefix's is named.
DOM0_DHCP ?= 1
MUSL_MALLOC = __libc_malloc_impl|__libc_malloc|__simple_malloc|__malloc_context
DOM0_SRCS := Makefile mk/cc.mk $(shell find bin/swm-wl lib vmm -type f \( \
	-name '*.[ch]' -o -name Makefile -o -name '*.xml' -o -name '*.data' \
	-o -name '*.mk' \))
DOM0_STAMP = $(BUILDDIR)/dom0-flags
# In the chroot: dom0_libs, the tree's libraries but libsession (its
# monitor archive too); dom0_wl <tree> <1 for the TEST build>, libsession
# and swm-wl in <tree>.  The TEST tree's other libraries, libtt among
# them, are the tree's (dom0_test_libs).
DOM0_LIBS = libcompat libswm libbus libtt libkeys
DOM0_LIB_FLAGS = DOM0=$(MUSL_PBD)/dom0 DOM0_DHCP=$(DOM0_DHCP) HOST_ROOTFS=0
dom0_libs = for l in $(DOM0_LIBS); do \
		make -C lib/$$l BUILDDIR=$(MUSL_TBD) $(DOM0_LIB_FLAGS); \
	done
dom0_test_libs = for l in $(DOM0_LIBS); do \
		d=$(MUSL_TEST_TBD)/lib/$$l; mkdir -p $(MUSL_TEST_TBD)/lib && \
		{ [ -L $$d ] || rm -rf $$d; } && ln -sfn $(MUSL_TBD)/lib/$$l $$d; \
	done
dom0_wl = make -C lib/libsession BUILDDIR=$(1) $(DOM0_LIB_FLAGS) \
	    TEST_NIC=$(2); \
	make -C bin/swm-wl static BUILDDIR=$(1) DOM0=$(MUSL_PBD)/dom0 \
	    SCANNER=$(MUSL_PBD)/dom0/prefix/bin/wayland-scanner \
	    VERSION_FILE=/scrotwmos$(patsubst $(CURDIR)%,%,$(VERSION_FILE)) \
	    TEST_CRASH=$(2)

# A dom0 binary is the initramfs-as-OS TCB: fully static (no interpreter,
# no DT_NEEDED: there is no loader and no .so on the dom0), and W^X (no
# segment writable and executable, the stack's included).  readelf must
# read it at all, or a count of nothing would pass a corrupt file.
dom0_static = f=$(1); \
	readelf -h $$f >/dev/null 2>&1 || \
	    { echo "$(2): $$f is not a readable ELF" >&2; exit 1; }; \
	i=$$(readelf -l $$f | grep -c INTERP || :); \
	n=$$(readelf -d $$f | grep -c NEEDED || :); \
	[ "$$i" -eq 0 ] && [ "$$n" -eq 0 ] || { echo "$(2) is not fully" \
	    "static (INTERP $$i, DT_NEEDED $$n)" >&2; exit 1; }; \
	! readelf -lW $$f | grep -E 'LOAD|GNU_STACK' | grep -q RWE || \
	    { echo "$(2) has a W+X segment" >&2; exit 1; }

$(DOM0_STAMP): dom0-stamp
	@case '$(DOM0_DHCP)' in 0|1) ;; *) \
	    echo "DOM0_DHCP is 0 or 1" >&2; exit 1 ;; esac
	@mkdir -p $(BUILDDIR)
	@printf '%s\n' '$(DOM0_DHCP)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(DOM0_DHCP)' > $@
dom0-stamp:

# B1 (doc/design-gfx-all-vm.md, "The measure"): a dom0 binary, $(1), named
# $(2), holds none of Mesa's: iris, GBM, EGL, a Vulkan driver, the shader
# compiler.  nm must read its symbols, or an absence would prove nothing.
B1_MESA = iris_screen_create|gbmint_get_backend|eglGetDisplay|\
	vk_icdGetInstanceProcAddr|nir_shader_create
b1_no_mesa = { nm $(1) | grep -qE ' [Tt] main$$' || \
	    { echo "nm cannot read $(2)'s symbols" >&2; exit 1; }; } && \
	m=$$(nm $(1) | grep -E ' [A-Za-z] ($(B1_MESA))$$' | \
	    awk '{ print $$NF }' | head -1) && \
	{ [ -z "$$m" ] || { echo "$(2) has Mesa in it: $$m (B1)" >&2; \
	    exit 1; }; }

# ttvm holds no key (doc/design-byol-timetravel.md, "The tools"): swm-tt
# links no key code, libkeys's, dm-crypt's or libtt's own (tt.c), read
# from its symbols as B1 is.
TT_KEY_SYMS = keys_|bcrypt_pbkdf|dmcrypt_|dm_|tt_
tt_no_key = { nm $(1) | grep -qE ' [Tt] main$$' || \
	    { echo "nm cannot read swm-tt's symbols" >&2; exit 1; }; } && \
	m=$$(nm $(1) | grep -E ' [A-Za-z] ($(TT_KEY_SYMS))' | \
	    awk '{ print $$NF }' | head -1) && \
	{ [ -z "$$m" ] || { echo "swm-tt has key code in it: $$m" >&2; \
	    exit 1; }; }

# A test switch's words in its binary, its runtime warning: the crash
# key, qemu's e1000e row, a seccomp census, the PCI test build's device.
# #error keeps each out of a build without SWM_TEST_BUILD, but a census
# or TEST build defines that itself, so what ships is read for them.  A
# new test switch warns at run time in words of its own, named here.
CRASH_MARK = the TEST release.s crash key
NIC_MARK = test: e1000e
CENSUS_MARK = census build, denials are logged
PCI_MARK = the PCI test build
TEST_MARKS = $(CRASH_MARK)|$(NIC_MARK)|$(CENSUS_MARK)|$(PCI_MARK)
# no_test_build <key> <goal> <binary>...: unless the key is test, no
# binary holds a test switch's words; one grep cannot read is refused too.
no_test_build = $(if $(filter test,$(1)),:,for f in $(3); do \
	r=0; grep -qaE '$(TEST_MARKS)' $$f || r=$$?; \
	[ $$r -eq 1 ] || { echo "$(2): $$f is a test build, or cannot be" \
	    "read: RELEASE_KEY=test alone takes one" >&2; exit 1; }; done)

# dom0_wl_checks <swm-wl> <1 for the TEST build> and dom0_vmm_checks
# <swm-vmm>: the checks of what was built; a binary that fails one is
# removed (it is root's: make's own delete on error cannot), or the next
# make would trust it.
# What runs before main in PID 1: its libraries' constructors (no Mesa,
# no libstdc++), 2 with the pins of bin/swm-wl/upstream, 158 when Mesa
# was linked in.  A new one is read before this number moves.
DOM0_INIT_MAX = 2
dom0_wl_checks = $(call dom0_static,$(1),swm-wl) && \
	{ nm $(1) | grep -q ' T main$$' || \
	    { echo "nm cannot read swm-wl's symbols" >&2; exit 1; }; } && \
	d=0 && { ! nm $(1) | grep -q ' T net_dhcp_parse$$' || d=1; } && \
	{ [ $$d = $(DOM0_DHCP) ] || { echo "swm-wl has the DHCP client:" \
	    "$$d, DOM0_DHCP=$(DOM0_DHCP)" >&2; exit 1; }; } && \
	{ ! grep -qa 'rootfsislash-is-ok-with-me' $(1) || \
	    { echo "swm-wl takes the host-root flag" >&2; exit 1; }; } && \
	t=0 && { ! grep -qa '$(CRASH_MARK)' $(1) || \
	    t=1; } && \
	{ [ $$t = $(2) ] || { echo "swm-wl has the crash key:" \
	    "$$t, a TEST build $(2)" >&2; exit 1; }; } && \
	t=0 && { ! grep -qa '$(NIC_MARK)' $(1) || t=1; } && \
	{ [ $$t = $(2) ] || { echo "swm-wl gives qemu's e1000e:" \
	    "$$t, a TEST build $(2)" >&2; exit 1; }; } && \
	$(call b1_no_mesa,$(1),swm-wl) && \
	{ ! nm $(1) | grep -qE ' [A-Za-z] (gbm_[a-z]|egl[A-Z]|gl[A-Z])' || \
	    { echo "swm-wl calls GBM, EGL or GL: dom0 draws with the CPU" \
	    "alone (Rule 1)" >&2; exit 1; }; } && \
	{ nm $(1) | grep -qE ' [Tt] wlr_pixman_renderer_create$$' && \
	    ! nm $(1) | grep -qE \
	    ' [Tt] wlr_(gles2_renderer|gbm_allocator)_create' || \
	    { echo "swm-wl does not link the wlroots with no renderer named" \
	    >&2; exit 1; }; } && \
	{ ! nm $(1) | grep -qE ' swm_iris_read_async$$' || \
	    { echo "swm-wl defines a hook of Mesa's: swm-screen's alone" \
	    >&2; exit 1; }; } && \
	{ ! nm $(1) | \
	    grep -qE ' [Tt] wlr_drm_lease_v1_manager_create$$' || \
	    { echo "swm-wl offers DRM leases: a client would hold a file of" \
	    "dom0's master (doc/design-dom0-priority.md, Rule 3)" >&2; \
	    exit 1; }; } && \
	{ ! nm $(1) | grep -qiE 'llvm|clang' || \
	    { echo "swm-wl has LLVM or clang in it" >&2; exit 1; }; } && \
	{ ! nm $(1) | grep -qE ' [TtWw] _*dlopen$$' && \
	    ! grep -qaE '_gbm\.so|_dri\.so|libgallium[^ ]*\.so' $(1) || \
	    { echo "swm-wl can load a library" >&2; exit 1; }; } && \
	{ readelf -h $(1) | grep -q 'Type: *DYN' || \
	    { echo "swm-wl is not position independent" >&2; exit 1; }; } && \
	n=$$(readelf -SW $(1) | awk '$$2 == ".init_array" \
	    { print int(strtonum("0x" $$6) / 8) }') && \
	{ [ -n "$$n" ] && [ "$$n" -le $(DOM0_INIT_MAX) ] || \
	    { echo "swm-wl runs $$n constructors before main, more than" \
	    "$(DOM0_INIT_MAX) (DOM0_INIT_MAX): read what is new" >&2; \
	    exit 1; }; }
dom0_vmm_checks = $(call dom0_static,$(1),swm-vmm) && \
	$(call b1_no_mesa,$(1),swm-vmm) && \
	{ ! nm $(1) | grep -qE ' ($(MUSL_MALLOC))$$' || \
	    { echo "swm-vmm links musl's allocator: it would map" >&2; exit 1; }; } && \
	{ nm $(1) | grep -q ' T brk_morecore$$' || \
	    { echo "swm-vmm is not on the brk heap" >&2; exit 1; }; }

# The DHCP client is in swm-wl exactly when DOM0_DHCP says (net_dhcp_parse
# is extern only in a DHCP build); nm must read its symbols, or an absence
# would prove nothing.  The host-root flag is a dev build's
# (SWM_HOST_ROOTFS): the dom0's swm-wl has not its words.  The crash
# key's words and the e1000e row are in swm-wl exactly when it is the
# TEST build.  swm-wl and swm-vmm hold no Mesa (B1; doc/design-gfx-all-vm.md,
# decision 19):
# swm-wl draws with pixman alone, on the wlroots built with no renderer
# named (mk/agent.mk, wlr-pixman), and calls no GBM, EGL or GL; nor does
# it define the hooks Mesa's iris reads (bin/swm-wl/mesa.patch), which
# are swm-screen's; no LLVM, no library named to load (there is no
# loader).  The VMM's filter kills it on mmap: its heap is the brk heap,
# and musl's allocator, which maps, is not in it at all.  Built as
# BUILD_UID in the chroot; check-vm-switch runs swm-vmm as the user.
# dom0_done <checks> <swm-wl, then what else it built>: a line after the
# build in the root (musl_chroot), which is a line of its own: a make -n
# runs that line's make, and so would every line of a define it began.
define dom0_done
@( $(1) ) || { sudo -n rm -f $(2); exit 1; }
sudo -n chmod 0755 $(2)
sudo -n touch $(2)
@size $(firstword $(2)) | sed 1d | { read t d b rest; echo "swm-wl:" \
    "$$(wc -c < $(firstword $(2))) bytes, text $$t data $$d bss $$b"; }
endef
$(MUSL_WL) $(MUSL_VMM) &: $(MUSL_PREFIX_DONE) $(DOM0_SRCS) $(DOM0_STAMP) \
    $(VERSION_FILE)
	$(call musl_chroot,$(dom0_libs); $(call dom0_wl,$(MUSL_TBD),0); \
	    make -C vmm BUILDDIR=$(MUSL_TBD))
	$(call dom0_done,$(call dom0_wl_checks,$(MUSL_WL),0) && \
	    $(call dom0_vmm_checks,$(MUSL_VMM)),$(MUSL_WL) $(MUSL_VMM))
$(MUSL_WL_TEST): $(MUSL_PREFIX_DONE) $(DOM0_SRCS) $(DOM0_STAMP) \
    $(VERSION_FILE)
	$(call musl_chroot,$(dom0_libs); $(dom0_test_libs); \
	    $(call dom0_wl,$(MUSL_TEST_TBD),1))
	$(call dom0_done,$(call dom0_wl_checks,$(MUSL_WL_TEST),1),$(MUSL_WL_TEST))

# vmm-gfx (doc/design-vmm-gfx.md), static in the same root against the
# same prefix: virglrenderer for native context alone, no Venus, no
# Mesa (doc/design-gfx-all-vm.md).  Its own link proves what is
# in it: each call it makes (bin/vmm-gfx/Makefile).  Its checks: a dom0
# binary's (static, W^X, position independent); no iris (native context
# runs no Mesa driver on the host); no LLVM; none of zink or the Venus
# driver, no vtest socket client, no RenderDoc (mk/mesa-links.mk); no vkr,
# no anv, no Vulkan entry point (Venus runs in the gfx VM); a bound on
# what runs before main.  vrend's libepoxy loads GL by name; vmm-gfx
# never calls it, and its root has no library to load.  Its size
# printed.  The binary's time is when its checks last passed: the make
# inside relinks only for its own inputs.
GFX_SRCS := $(shell find bin/vmm-gfx -type f \( -name '*.[ch]' -o \
	-name Makefile \)) mk/part.mk mk/cc.mk vmm/vgpu_wire.h \
	vmm/vgpu_frame.h vmm/virtio_mmio.h \
	lib/libsession/seccomp.c lib/libsession/seccomp.h \
	lib/libsession/net_switch.c lib/libsession/net_switch.h \
	lib/libsession/session.h lib/libsession/sysfs.c lib/libsession/sysfs.h \
	regress/test_vgfx_hw.c regress/gfx_hw.c regress/gfx_hw.h regress/vn_cs.h
# The census build (bin/vmm-gfx/seccomp_gfx.c): make musl-dom0
# VMM_GFX_CENSUS=1.  A stamp named for the flag makes a flip relink.
GFX_CENSUS = $(BUILDDIR)/.gfx-census.$(if $(VMM_GFX_CENSUS),on,off)
GFX_BUILD = make -C bin/vmm-gfx static test $(MUSL_DOM0) \
	$(if $(VMM_GFX_CENSUS),VMM_GFX_CENSUS=1)
$(GFX_CENSUS):
	@mkdir -p $(BUILDDIR)
	@rm -f $(BUILDDIR)/.gfx-census.on $(BUILDDIR)/.gfx-census.off
	@touch $@
# What runs before main in dom0's vmm-gfx: virglrenderer's constructors,
# 2 with virglrenderer 1.3.0 and no anv.  A new one is read before this
# number moves.
GFX_INIT_MAX = 2
# Each vmm-gfx's checks, $(1) the binary, $(2) its name, $(3) its
# constructors' bound, $(4) that bound's name.
gfx_checks = $(call dom0_static,$(1),$(2)) && \
	{ nm $(1) | grep -q ' T main$$' || \
	    { echo "nm cannot read vmm-gfx's symbols" >&2; exit 1; }; } && \
	{ ! nm $(1) | grep -qE ' [Tt] iris_screen_create$$' || \
	    { echo "$(2) has iris in it" >&2; exit 1; }; } && \
	{ ! nm $(1) | grep -qiE 'llvm|clang' || \
	    { echo "$(2) has LLVM or clang in it" >&2; exit 1; }; } && \
	{ readelf -h $(1) | grep -q 'Type: *DYN' || \
	    { echo "$(2) is not position independent" >&2; exit 1; }; } && \
	n=$$(readelf -SW $(1) | awk '$$2 == ".init_array" \
	    { print int(strtonum("0x" $$6) / 8) }') && \
	{ [ -n "$$n" ] && [ "$$n" -le $(3) ] || \
	    { echo "$(2) runs $$n constructors before main, more than" \
	    "$(3) ($(4)): read what is new" >&2; \
	    exit 1; }; } && \
	$(call MESA_LINKS,vmm-gfx,$(1))
GFX_CHECKS = $(call gfx_checks,$(MUSL_GFX),vmm-gfx,$(GFX_INIT_MAX), \
	GFX_INIT_MAX) \
	&& { grep -qa 'a message not a MAPX or EXPORTX' $(MUSL_GFX) && \
	    ! grep -qa "the gfx VM's vmm-gfx takes none" $(MUSL_GFX) || \
	    { echo "vmm-gfx has no frame channel, or the gfx VM's refusal:" \
	    "is it the gfx VM's?" >&2; exit 1; }; } \
	&& { ! nm $(MUSL_GFX) | grep -qE ' [TtDdBbRr] (vkr_[a-z_]+|anv_[a-z_]+|vk_icdGetInstanceProcAddr)$$' || \
	    { echo "vmm-gfx has Venus or anv in it: the gfx VM's alone" \
	    >&2; exit 1; }; }
$(MUSL_GFX): $(MUSL_PREFIX_DONE) $(GFX_SRCS) Makefile \
    $(GFX_CENSUS) mk/mesa-links.mk
	$(call musl_chroot,$(GFX_BUILD))
	@( $(GFX_CHECKS) ) || { sudo -n rm -f $@; exit 1; }
	sudo -n chmod 0755 $@
	sudo -n touch $@
	@size $@ | sed 1d | { read t d b rest; echo "vmm-gfx: $$(wc -c \
	    < $@) bytes, text $$t data $$d bss $$b"; }

musl-dom0: $(MUSL_WL) $(MUSL_VMM) $(MUSL_GFX)

# The gfx VM's vmm-gfx (doc/design-gfx-vm.md, decisions 38 and 47), linked
# in the root beside dom0's from the same sources with GFXVM, against
# mk/agent.mk's gfx VM virglrenderer: dom0's checks, and the roles kept
# apart -- no frame channel, no MAPX, no native-context renderer in it.
# It goes into the gfx VM's image, not dom0's package.
GFXVM_BUILD = make -C bin/vmm-gfx gfxvm $(MUSL_DOM0) \
	$(if $(VMM_GFX_CENSUS),VMM_GFX_CENSUS=1)
# Measured: 76; anv's and libstdc++'s are most of them.
GFXVM_INIT_MAX = 76
GFXVM_CHECKS = $(call gfx_checks,$(MUSL_GFXVM),vmm-gfx (gfx VM), \
	$(GFXVM_INIT_MAX),GFXVM_INIT_MAX) && \
	for f in init settype destroy; do nm $(MUSL_GFXVM) | \
	    grep -qE " [Tt] pthread_mutexattr_$$f$$" || \
	    { echo "vmm-gfx (gfx VM): Mesa's weak pthread_mutexattr_$$f" \
	    "is null" >&2; exit 1; }; done && \
	{ grep -qa "the gfx VM's vmm-gfx takes none" $(MUSL_GFXVM) && \
	    ! grep -qa 'a message not a MAPX or EXPORTX' $(MUSL_GFXVM) || \
	    { echo "the gfx VM's vmm-gfx has a frame channel" >&2; \
	    exit 1; }; } && \
	{ ! nm $(MUSL_GFXVM) | grep -qE ' [Tt] i915_renderer_create$$' || \
	    { echo "the gfx VM's vmm-gfx has the native-context renderer" \
	    >&2; exit 1; }; }
# After dom0's: the two builds share bin/vmm-gfx's objects and parts, and
# a parallel make must not write them twice at once.
$(MUSL_GFXVM): $(MUSL_PREFIX_DONE) $(GFX_SRCS) Makefile \
    $(GFX_CENSUS) mk/mesa-links.mk | $(MUSL_GFX)
	$(call musl_chroot,$(GFXVM_BUILD))
	@( $(GFXVM_CHECKS) ) || { sudo -n rm -f $@; exit 1; }
	sudo -n chmod 0755 $@
	sudo -n touch $@
	@size $@ | sed 1d | { read t d b rest; echo "vmm-gfx (gfx VM):" \
	    "$$(wc -c < $@) bytes, text $$t data $$d bss $$b"; }

musl-gfxvm: $(MUSL_GFXVM)

# The gfx VM's image takes it (kernel's initramfs-gfxvm.list), stripped and
# written only when it changes, as the agent is: its libraries are built
# with the tree's -g, and 139 MB of debug info is no part of the image.
$(KOUT)/vmm-gfx: $(MUSL_GFXVM)
	$(static_check)
	mkdir -p $(@D)
	objcopy --strip-all $< $@.tmp
	if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi
# The net VM's supplicant, from the prefix the musl root builds.
$(MUSL_WPA): $(MUSL_PREFIX_DONE)
	test -x $@
$(KOUT)/wpa_supplicant: $(MUSL_WPA)
	$(static_check)
	mkdir -p $(@D)
	objcopy --strip-all $< $@.tmp
	if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi

# vmm-gfx on this box's Intel display GPU, on i915 (regress/test_vgfx_hw.c,
# built beside it): the real binary in a root of the render node alone,
# its capset, list and the patch's refusals, one empty batch run.  A box
# with no Intel GPU on i915 says so and skips.  As the user.
check-gfx: $(MUSL_GFX)
	unset LD_PRELOAD; $(MUSLTREE)/bin/vmm-gfx/test_vgfx_hw $(MUSL_GFX)

# fuzz_vgfx_race (regress/fuzz_vgfx_race.c): vmm-gfx's server on this
# box's GPU while the guest writes every blob it maps, under libFuzzer,
# ASan and UBSan, built in the root beside vmm-gfx with virglrenderer
# built again under them (mk/agent.mk's fuzz-virgl), and again with each
# fix it proves undone (9368c896's unmap, the patch's object removal).
# check-gfx-fuzz runs them at a fixed seed and count where the GPU
# table's row allows (regress/gfx_fuzz.sh), and says so and stops
# elsewhere; then, on x86_64, fuzz_vgfx_race_gfxvm through the gfx VM
# (regress/test_gfxvm_fuzz.sh; doc/design-gfx-vm.md), inside the
# gfxvm blob on this box's Intel GPU.  It hangs the GPU at times (the
# design's Risk 1): a test box's, never in check-all.
MUSL_GFX_FUZZ = $(MUSLTREE)/bin/vmm-gfx/fuzz_vgfx_race
GFX_FUZZ_BUILD = $(MUSL_AGENT) fuzz-virgl && \
	make -C bin/vmm-gfx fuzz fuzz-gfxvm $(MUSL_DOM0)
$(MUSL_GFX_FUZZ): $(MUSL_GFX) $(MUSL_GFXVM) regress/fuzz_vgfx_race.c \
    regress/gfx_hw.c regress/gfx_hw.h mk/agent.mk
	$(dl_fetch)
	$(call musl_chroot,$(GFX_FUZZ_BUILD))
check-gfx-fuzz.goal = check-gfxvm-fuzz
check-gfx-fuzz.needs = kernel libsession libcompat libkeys
check-gfx-fuzz: $(MUSL_GFX_FUZZ) vmm
	unset LD_PRELOAD; sh regress/gfx_fuzz.sh $(MUSLROOT) \
	    $(MUSLTREE)/bin/vmm-gfx $(BUILDDIR)/gfx-fuzz
	$(if $(KX86),unset LD_PRELOAD; $(REGRESS))

# The scrotwmos package, in the local repo $(PKGREPO) (make kernel-host
# extracts it as the dom0's root): no dependencies.  It carries the static
# swm-wl, swm-vmm and vmm-gfx, stripped; the default dom0 config; the bar
# font, straight from terminus-font's .xbps (all of Terminus' .otb, so
# bar_font can pick any size), not the package and what it would drag;
# libinput's device quirks from the prefix (the static build's compiled
# default is the build tree, not there on the appliance); and the tree a
# VM's kernel is found and verified in, as the launcher walks up to it
# from swm-wl (kernel/TREE, the marker; kernel.pub; the signed index
# and the guest-std, netvm, ttvm, screen and gfxvm blobs), verified here
# as the launcher will; and beside the blobs the guest's native-context Mesa and the
# manifest of the glibc root that built it (make nctx-mesa), verified the
# same way: dom0 only carries them, for a VM.  Its version is the commit
# count, so a newer build wins xbps' compare (that is what makes
# xbps-install -u an update).  The tree is held to the dom0's three
# programs (mk/dom0-payload.mk) before it is packed, and the repo keeps one
# scrotwmos.  The files it packs are read from the kernel index when the
# recipe runs, after the kernels and the overlay it depends on.  It
# depends on each one's index stamp, not the file: a blob made again here
# (an input changed since make kernel) is then signed and indexed too,
# not copied unsigned to fail the verify below.
PKGREPO = $(BUILDDIR)/pkg
PKG_STAMP = $(PKGREPO)/scrotwmos.stamp
PKG_STAGE = $(BUILDDIR)/pkg-stage
PKG_COUNT := $(shell git rev-list --count HEAD 2>/dev/null)
PKGVER = scrotwmos-0.$(PKG_COUNT)_1
# The VM kernels and archives, each a line of the kernel index: the
# release's kernels/ ($(REL)/kernels), which swmtool lays in each world's
# kernel store; the package carries none.  VM_LINES prints the first line
# of each, as the launcher takes it.
VM_FLAVORS = guest-std netvm ttvm screen gfxvm nctx-mesa \
	nctx-mesa-manifest $(addprefix gpu-fw-,$(GPUFW_FAMS))
VM_KDONE = $(call KDONE,guest-std) $(call KDONE,netvm) $(call KDONE,ttvm) \
	$(call KDONE,screen) $(call KDONE,gfxvm) $(KOUT)/.indexed-nctx-mesa \
	$(KOUT)/.indexed-gpu-fw
VM_LINES = awk -v f='$(VM_FLAVORS)' 'BEGIN { n = split(f, a, " "); \
	for (i = 1; i <= n; i++) w[a[i]] = 1 } ($$1 in w) && !s[$$1]++' \
	$(KOUT)/index
PKG_KT = $(PKG_STAGE)/usr/local
# The bar font: terminus-font's .xbps, downloaded once (into a private
# root, so xbps writes its metadata there and uses only the musl repos
# named, not the host's) and kept; fetched again when the mirror changes.
FONT_DIR = $(BUILDDIR)/pkg-font
FONT_XBPS = $(FONT_DIR)/terminus-font.xbps
$(FONT_DIR)/mirror: pkg-font-stamp
	@mkdir -p $(@D)
	@printf '%s\n' '$(MIRROR)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(MIRROR)' > $@
pkg-font-stamp:
$(FONT_XBPS): $(FONT_DIR)/mirror
	rm -rf $(FONT_DIR)/root $(FONT_DIR)/pkgs
	install -d $(FONT_DIR)/root/var/db/xbps/keys
	cp /var/db/xbps/keys/*.plist $(FONT_DIR)/root/var/db/xbps/keys/
	XBPS_ARCH=$(MUSL_ARCH) xbps-install -y -S -i -r $(FONT_DIR)/root \
	    -c $(FONT_DIR)/pkgs -D -R $(MIRROR)/musl \
	    -R $(MIRROR)/musl/nonfree terminus-font >/dev/null
	mv $(FONT_DIR)/pkgs/terminus-font-*.xbps $@
	touch $@
	rm -rf $(FONT_DIR)/root $(FONT_DIR)/pkgs

PKG_DESC = scrotwmos dom0 (fully-static swm-wl, swm-vmm and vmm-gfx, \
	self-contained)

# A TEST release's package carries the TEST swm-wl; its stamp names the
# one taken, so a change of key to or from test packs, and reads the
# package for a test build (no_test_build), again.
PKG_WL = $(if $(filter test,$(RELEASE_KEY)),$(MUSL_WL_TEST),$(MUSL_WL))
PKG_DOM0_STAMP = $(BUILDDIR)/pkg-dom0
$(PKG_DOM0_STAMP): dom0-stamp
	@mkdir -p $(BUILDDIR)
	@printf '%s\n' '$(PKG_WL)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(PKG_WL)' > $@

$(PKG_STAMP): $(PKG_WL) $(MUSL_VMM) $(PKG_DOM0_STAMP) $(MUSL_GFX) \
    $(FONT_XBPS) kernel/TREE $(KPIN) \
    scripts/appliance/dom0.conf mk/dom0-payload.mk
	@case '$(PKG_COUNT)' in '' | *[!0-9]*) echo "pkg: no commit count" \
	    "from git: no version for the package" >&2; exit 1 ;; esac
	@$(call no_test_build,$(RELEASE_KEY),pkg,$(PKG_WL) $(MUSL_VMM) \
	    $(MUSL_GFX))
	rm -rf $(PKG_STAGE)
	install -D -m 0755 $(PKG_WL) $(PKG_KT)/bin/swm-wl
	strip --strip-all $(PKG_KT)/bin/swm-wl
	install -D -m 0755 $(MUSL_VMM) $(PKG_KT)/bin/swm-vmm
	strip --strip-all $(PKG_KT)/bin/swm-vmm
	install -D -m 0755 $(MUSL_GFX) $(PKG_KT)/bin/vmm-gfx
	strip --strip-all $(PKG_KT)/bin/vmm-gfx
	install -D -m 0644 kernel/TREE $(PKG_KT)/kernel/TREE
	install -D -m 0644 $(KPIN) \
	    $(PKG_KT)/kernel/keys/kernel.pub
# build/, empty: the world's kernel store mounts over it (the monitor).
	install -d -m 0755 $(PKG_KT)/build
# The bar font's files, from the kept .xbps.
	zstd -dcq $(FONT_XBPS) | \
	    tar -C $(PKG_STAGE) -xf - ./usr/share/fonts/terminus
	test -e $(PKG_STAGE)/usr/share/fonts/terminus/ter-u16n.otb
	install -d -m 0755 $(PKG_STAGE)/usr/share/libinput
	cp $(MUSLPREFIX)/prefix/share/libinput/*.quirks \
	    $(PKG_STAGE)/usr/share/libinput/
	install -D -m 0644 scripts/appliance/dom0.conf \
	    $(PKG_STAGE)/etc/scrotwmos/dom0.conf
# The builder's umask is not the dom0's: no one but the owner writes.
	chmod -R go-w $(PKG_STAGE)
	$(call dom0_payload_check,$(PKG_STAGE),package)
	cd $(PKG_STAGE) && xbps-create -A $(MUSL_ARCH) -n $(PKGVER) \
	    -m "Marco Peereboom <marco@peereboom.us>" \
	    -s "$(PKG_DESC)" \
	    -F /etc/scrotwmos/dom0.conf .
	install -d $(PKGREPO)
	rm -f $(PKGREPO)/scrotwmos-*.xbps
	mv $(PKG_STAGE)/$(PKGVER).$(MUSL_ARCH).xbps $(PKGREPO)/
	XBPS_ARCH=$(MUSL_ARCH) xbps-rindex -c $(PKGREPO)
	XBPS_ARCH=$(MUSL_ARCH) xbps-rindex -a \
	    $(PKGREPO)/$(PKGVER).$(MUSL_ARCH).xbps
	rm -rf $(PKG_STAGE)
	touch $@

pkg: $(PKG_STAMP)

# The host kernel's initramfs is the dom0's root, made from the package
# (the kernels above); here, after the package's rule, so make knows it.
# The archive has no entry for an empty directory (xbps names one in
# files.plist's dirs), so the mount points are made here, the kernel
# store's usr/local/build/ among them.
$(KOUT)/dom0root.done: $(PKG_STAMP) $(KOUT)/mkkeymap $(KOUT)/keymap-layout \
    mk/dom0-payload.mk
	rm -f $@
	r=$(KOUT)/dom0root; rm -rf $$r && mkdir -p $$r && \
	pkg=$$(ls $(PKGREPO)/scrotwmos-*.$(MUSL_ARCH).xbps | head -1) && \
	zstd -dcq $$pkg | tar -C $$r -xf - ./usr ./etc && \
	[ -x $$r/usr/local/bin/swm-wl ] && \
	install -d $$r/etc/scrotwmos && \
	$(KOUT)/mkkeymap $$(cat $(KOUT)/keymap-layout) > \
	    $$r/etc/scrotwmos/keymap.xkb && \
	$(KOUT)/mkkeymap us > $$r/etc/scrotwmos/keymap-us.xkb && \
	install -m 0644 /dev/null $$r/etc/resolv.conf && \
	printf 'root:x:0:0:root:/root:/bin/false\n_swm:x:989:989:scrotwm compositor:/home/_swm:/bin/false\n' > $$r/etc/passwd && \
	printf 'root:x:0:\n_swm:x:989:\nkvm:x:990:\n_gpu:x:988:_swm\n' > $$r/etc/group && \
	install -d -m 0700 $$r/home/_swm && \
	for d in proc sys dev run tmp dev/pts dev/shm run/scrotwmos \
	    usr/local/build; do \
		install -d $$r/$$d || exit 1; \
	done && \
	ln -sf usr/local/bin/swm-wl $$r/init && \
	chmod -R go-w $$r
	$(call dom0_payload_check,$(KOUT)/dom0root,image)
	touch $@
$(KOBJ)/host/arch/$(KARCH)/boot/$(KIMAGE): $(KOUT)/dom0root.done \
    $(KOUT)/dom0.devnodes

# --- the install media (doc/building.md, "Build") ----------------------------
#
# The live installer the media boots, each part made again only from what
# changed: a glibc Void tree (the packages below, from MIRROR), remade when
# the list or the mirror changes; swmtool, the release and media-init
# staged into it; the installer kernel, that tree as its initramfs (make
# kernel-installer's targets); that kernel signed with the installer key
# swminstall pins (mkkeys -i for the TEST key, swmtool release sign -i with
# INSTALLER_SEC for a key directory); then the image: one MBR partition of
# type 0xef (an MBR, not a GPT: the image goes to a stick of any size, and a
# GPT's backup header would sit at the image's end), FAT, swminstall as the
# loader and the signed PE beside it, and its sha256.  The package install,
# the tree's ownership and the loop mount are root's (sudo -n); the rest is
# the user's.  RELEASE_OUT is the release it stages, MEDIA_OUT the image.
# Set here, before a rule names the release's files: make expands a
# rule's prerequisites as it reads the rule.
RELEASE_OUT ?= $(BUILDDIR)/release
REL = $(RELEASE_OUT)
RELEASE_FILES = $(REL)/swmstub.efi $(REL)/swmstub.signed $(REL)/keymaps/.made \
	$(REL)/dom0.signed $(REL)/byol/.made \
	$(REL)/repo/$(WORLD_ARCH)-repodata $(REL)/kernels/index.sig
# What runs that the release carries: byol's programs, the dom0 image's
# (the package's, dom0.signed's initramfs) and the gfx VM's vmm-gfx.  The
# worlds' repo packs byol's scrotwmd and swmtool.
REL_BINS = $(addprefix $(REL)/byol/build/,bin/swm-wl/swm-wl \
	bin/scrotwmctl/scrotwmctl bin/scrotwmd/scrotwmd bin/ttd/ttd \
	bin/tt/tt \
	bin/swm-exchange/swm-exchange \
	static/swmtool \
	vmm/swm-vmm vmm-gfx/vmm-gfx) \
	$(addprefix $(KOUT)/dom0root/usr/local/bin/,swm-wl swm-vmm vmm-gfx) \
	$(KOUT)/vmm-gfx
MEDIA_DIR = $(BUILDDIR)/media
LIVE = $(MEDIA_DIR)/live
INSTALLER_ROOT ?= $(LIVE)
MEDIA_OUT ?= $(BUILDDIR)/install-media.img
# Beside it: its manifest, and the installer key's signature over the
# image's and the manifest's sha256; the build host's packages, an input
# of the image (below, after the image).
MEDIA_MANIFEST = $(MEDIA_OUT).manifest
MEDIA_SIG = $(MEDIA_OUT).SHA256.sig
HOST_MANIFEST = $(MEDIA_DIR)/host.manifest
MEDIA_NAME = $(notdir $(abspath $(RELEASE_KEY)))
MEDIA_PKGS = base-files glibc libxcrypt bash coreutils sed grep util-linux \
	kbd ncurses dosfstools xfsprogs cryptsetup xbps eudev iproute2 dhcpcd \
	ca-certificates tzdata vim binutils openssh less file procps-ng \
	pciutils usbutils iputils psmisc lsof strace mdocml \
	wpa_supplicant wireless-regdb linux-firmware-network qrencode gzip
# What swmtool and media-init run, and the mirror's TLS roots: all there,
# or the media fails on metal only, after the erase.  qrencode: swmtool
# totp's QR codes for a phone (installer/tpm.c totp_enroll).  loadkeys
# and gzip: swmtool keyboard's console maps, each a .map.gz.
LIVE_TOOLS = sh setsid chvt stty sed tee dmesg udevd udevadm ip dhcpcd \
	sfdisk blockdev blkdiscard wipefs mkfs.vfat mkfs.xfs cryptsetup \
	xbps-install xbps-reconfigure chroot vim scp ssh strings readelf less \
	lspci mandoc wpa_supplicant wpa_cli pgrep pkill nl readlink \
	mount umount mkdir qrencode loadkeys gzip

# The appliance from this tree (doc/building.md), one graph: the install
# media, from the live tree, the release and swmtool it stages; the
# release from the scrotwmos package, the kernels and the worlds' repo;
# the package from the static dom0 binaries.  sudo -n: the media build
# loop-mounts.  RELEASE_KEY, RELEASE_SEC and INSTALLER_SEC as make release
# takes them; with no RELEASE_KEY it stops.  The build
# roots are held first, before anything is built (.WAIT): each from one
# mirror, the glibc root from the musl root's, their CLC tools the same,
# each refusal naming the command that mends it (CLC_SAME).  The package
# needs both, and a stale or mixed pair failed only after the kernels.
media: $(CLC_SAME) .WAIT $(MEDIA_OUT).sha256 $(MEDIA_SIG)
install-media media-files: $(MEDIA_OUT).sha256 $(MEDIA_SIG)
# A key directory's media: its installer key, the secret half to sign
# with, and a directory not named test.  Refused before anything builds;
# no RELEASE_KEY at all, by the release's refusal (below).
ifneq ($(filter media install-media media-files $(PROOF_GOALS), \
    $(MAKECMDGOALS)),)
ifneq ($(filter-out test,$(RELEASE_KEY)),)
ifeq ($(wildcard $(RELEASE_KEY)/installer.pub),)
$(error install-media: RELEASE_KEY=$(RELEASE_KEY): no installer.pub)
endif
ifeq ($(SCROTWMOS_SIGNER)$(wildcard $(INSTALLER_SEC)),)
$(error install-media: RELEASE_KEY=$(RELEASE_KEY): INSTALLER_SEC, its secret)
endif
ifeq ($(MEDIA_NAME),test)
$(error install-media: RELEASE_KEY=$(RELEASE_KEY): a key directory named test)
endif
endif
endif

$(MEDIA_DIR)/live-pkgs: media-stamps
	@mkdir -p $(@D)
	@printf '%s\n' '$(MIRROR) $(MEDIA_PKGS)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(MIRROR) $(MEDIA_PKGS)' > $@
# The net VM's built-in drivers, the firmware pick's input: copied when
# its bytes change, so a netvm relink that changed no driver keeps the
# live system.
$(MEDIA_DIR)/netvm-modinfo: $(call KDONE,netvm)
	@mkdir -p $(@D)
	@cmp -s $(KOBJ)/netvm/modules.builtin.modinfo $@ 2>/dev/null || \
	    cp $(KOBJ)/netvm/modules.builtin.modinfo $@
$(LIVE)/.base: $(MEDIA_DIR)/live-pkgs $(MEDIA_DIR)/netvm-modinfo \
    mk/live-firmware.mk
	@echo "install-media: the live system, from $(MIRROR)"
	sudo -n rm -rf $(LIVE)
	sudo -n install -d $(LIVE)/var/db/xbps/keys
	sudo -n sh -c 'cp /var/db/xbps/keys/*.plist $(LIVE)/var/db/xbps/keys/'
	sudo -n env XBPS_ARCH=x86_64 xbps-install -S -y -i -r $(LIVE) \
	    -R $(MIRROR) -c /var/cache/xbps $(MEDIA_PKGS) >/dev/null
	sudo -n env XBPS_ARCH=x86_64 xbps-reconfigure -r $(LIVE) -a \
	    > $(MEDIA_DIR)/reconfigure.log 2>&1 || { echo "install-media:" \
	    "xbps-reconfigure failed ($(MEDIA_DIR)/reconfigure.log)" >&2; exit 1; }
	@for t in $(LIVE_TOOLS); do \
		[ -x $(LIVE)/usr/bin/$$t ] || [ -x $(LIVE)/usr/sbin/$$t ] || \
		    { echo "install-media: the live system has no $$t" >&2; exit 1; }; \
	done
	@[ -s $(LIVE)/etc/ssl/certs/ca-certificates.crt ] || \
	    { echo "install-media: the live system has no CA bundle (the" \
	    "mirror is https)" >&2; exit 1; }
	@[ -s $(LIVE)/usr/share/hwdata/pci.ids ] || \
	    { echo "install-media: the live system has no pci.ids (hwids," \
	    "the wizard's card names)" >&2; exit 1; }
# The stick's Wi-Fi: of the firmware packages, the files its NIC and radio
# drivers ask for alone.
	$(call live_firmware,$(LIVE),$(word 2,$^),$(MEDIA_DIR)/live-firmware)
# The build user's tree from here: the kernel's initramfs maps it to 0.
	sudo -n chown -R $$(id -u):$$(id -g) $(LIVE)
	touch $@

# What the media is, and its key: by it swmtool plan knows it runs on the
# media, and media-init says TEST on its screen for the TEST keys, and NOT
# A RELEASE for a key directory marked not-a-release (the nightly's).
$(MEDIA_DIR)/media-key: media-stamps $(VERSION_FILE)
	@mkdir -p $(@D)
	@{ printf 'key=%s\n' '$(MEDIA_NAME)'; [ "$(RELEASE_KEY)" = test ] || \
	    [ ! -e "$(RELEASE_KEY)/not-a-release" ] || printf 'release=no\n'; \
	    printf 'version=%s\nbuilt=%s\n' \
	    '$(word 1,$(file <$(VERSION_FILE)))' \
	    '$(word 2,$(file <$(VERSION_FILE)))'; } > $@.tmp && \
	    { cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@; }

# swmtool and its manuals (man swmtool, man swmtool-answer: mandoc as
# man), the release (byol's tree and the worlds' repo with it), and
# media-init as /init; poweroff, halt and reboot, as the media has no init
# system to ask.
$(LIVE)/.staged: $(LIVE)/.base $(SWMTOOL_STATIC) $(MEDIA_DIR)/media-key \
    $(RELEASE_FILES) scripts/appliance/media-init scripts/appliance/media-power \
    installer/swmtool.8 installer/swmtool-answer.5
	@echo "install-media: swmtool, the release, media-init"
	@$(call no_test_build,$(RELEASE_KEY),install-media,$(SWMTOOL_STATIC) \
	    $(REL_BINS))
	rm -f $@
	install -D -m 0755 $(SWMTOOL_STATIC) $(LIVE)/opt/scrotwmos/bin/swmtool
	install -D -m 0644 installer/swmtool.8 \
	    $(LIVE)/usr/share/man/man8/swmtool.8
	install -D -m 0644 installer/swmtool-answer.5 \
	    $(LIVE)/usr/share/man/man5/swmtool-answer.5
	ln -sf mandoc $(LIVE)/usr/bin/man
	makewhatis $(LIVE)/usr/share/man
	rm -rf $(LIVE)/opt/scrotwmos/release
	install -d $(LIVE)/opt/scrotwmos/release
	install -m 0644 $(REL)/swmstub.efi $(REL)/swmstub.signed \
	    $(REL)/dom0.signed $(LIVE)/opt/scrotwmos/release/
	cp -R $(REL)/keymaps $(LIVE)/opt/scrotwmos/release/keymaps
	rm -f $(LIVE)/opt/scrotwmos/release/keymaps/.made
	cp -R $(REL)/byol $(LIVE)/opt/scrotwmos/release/byol
	rm -f $(LIVE)/opt/scrotwmos/release/byol/.made
	cp -R $(REL)/repo $(LIVE)/opt/scrotwmos/release/repo
	cp -R $(REL)/kernels $(LIVE)/opt/scrotwmos/release/kernels
	install -m 0755 scripts/appliance/media-init $(LIVE)/init
	install -m 0755 scripts/appliance/media-power \
	    $(LIVE)/opt/scrotwmos/bin/poweroff
	ln -sf poweroff $(LIVE)/opt/scrotwmos/bin/halt
	ln -sf poweroff $(LIVE)/opt/scrotwmos/bin/reboot
	install -d $(LIVE)/var/cache/xbps $(LIVE)/mnt $(LIVE)/efi
	: > $(LIVE)/etc/resolv.conf
	install -m 0644 $(MEDIA_DIR)/media-key $(LIVE)/etc/scrotwmos-media
	touch $@
# The installer kernel packs the staged tree, as a list in gen_init_cpio's
# words, not a directory: kbuild walks a directory with a sed, a stat and
# a readlink an entry, some 40 s on the live tree's ten thousand, where
# one find writes the list in a tenth of a second and the cpio is the
# same bytes.  Its lines as kbuild's walk writes them: in the walk's
# order, the owner that is the build's mapped to root
# (CONFIG_INITRAMFS_ROOT_UID), the tree itself left out.  A name with a
# space in it, which the list cannot hold, stops the build.  Written only
# when it changes.
$(KOUT)/installer.list: FORCE
	@[ -n "$(INSTALLER_ROOT)" ] && [ -x "$(INSTALLER_ROOT)/init" ] || \
	    { echo "kernel: no installer tree (INSTALLER_ROOT, with" \
	    "/init)" >&2; exit 1; }
	@mkdir -p $(@D)
	@r=$$(printf '%s' '$(INSTALLER_ROOT)' | sed -e 's://*:/:g'); \
	    find "$$r" -printf '%p %m %U %G %y %l\n' | LC_ALL=C sort | \
	    awk -v r="$$r" -v u=$$(id -u) -v g=$$(id -g) ' \
	    $$1 == r { next } \
	    NF != ($$5 == "l" ? 6 : 5) || ($$5 != "d" && $$5 != "f" && \
	    $$5 != "l") { print "kernel: " $$0 ": not a name the" \
	    " installer list holds" > "/dev/stderr"; exit 1 } \
	    { n = substr($$1, length(r) + 1); o = $$3 == u ? 0 : $$3; \
	    p = $$4 == g ? 0 : $$4 } \
	    $$5 == "d" { print "dir", n, $$2, o, p } \
	    $$5 == "f" { print "file", n, $$1, $$2, o, p } \
	    $$5 == "l" { print "slink", n, $$6, $$2, o, p }' > $@.tmp && \
	    { cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@; }
$(KOBJ)/installer/arch/$(KARCH)/boot/$(KIMAGE): $(KOUT)/installer.list
ifeq ($(INSTALLER_ROOT),$(LIVE))
$(KOUT)/installer.list: $(LIVE)/.staged
endif

# Its header as the release's: release/VERSION and the commit's date.
$(MEDIA_DIR)/media-sign: media-stamps
	@mkdir -p $(@D)
	@v="$$(cat release/VERSION) $$(git log -1 --format=%ct) $(abspath \
	    $(RELEASE_KEY))"; printf '%s\n' "$$v" | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' "$$v" > $@
$(MEDIA_DIR)/installer.signed: $(call KDONE,installer) $(MEDIA_DIR)/media-sign \
    | $(if $(filter test,$(RELEASE_KEY)),$(MKKEYS_BIN),$(SWMTOOL_STATIC))
	rm -f $@
	v=$$(cut -d' ' -f1 $(MEDIA_DIR)/media-sign); \
	d=$$(cut -d' ' -f2 $(MEDIA_DIR)/media-sign); \
	if [ "$(RELEASE_KEY)" = test ]; then \
		rm -rf $@.d && mkdir -p $@.d && \
		env -u SWM_IMAGE_ARCH -u SWM_IMAGE_HANDOFF -u MKKEYS_OTHERKEY \
		    SWM_IMAGE_VERSION=$$v SWM_IMAGE_DATE=$$d \
		    $(BUILDDIR)/regress/mkkeys -i $@.d $(call KBLOB,installer) && \
		mv $@.d/installer.signed $@ && rm -rf $@.d; \
	else \
		$(call sign_image,i,$$v,$$d,$(call KBLOB,installer),$@, \
		    $(INSTALLER_SEC),$(RELEASE_KEY)/installer.pub, \
		    $(SWMTOOL_STATIC)); \
	fi

# The image.  The partition is filled as root, through a loop device; the
# signed PE is read as the user and written by root.
$(MEDIA_OUT): $(MEDIA_DIR)/installer.signed $(BUILDDIR)/swmstub/swminstall.efi \
    $(HOST_MANIFEST)
	@mib=$$(( $$(stat -c %s $<) / 1048576 + 64 )); [ $$mib -ge 256 ] || \
	    mib=256; echo "install-media: $@ (ESP $$mib MiB)"; \
	rm -f $@ $@.tmp && truncate -s "$$(( mib + 2 ))M" $@.tmp && \
	printf 'label: dos\nstart=1MiB, size=%sMiB, type=ef, bootable\n' \
	    "$$mib" | sfdisk --quiet $@.tmp
	cat $< | sudo -n sh -euc ' \
		loop=; mnt=; \
		cleanup() { [ -z "$$mnt" ] || { umount "$$mnt" 2>/dev/null; \
		    rmdir "$$mnt"; }; [ -z "$$loop" ] || losetup -d "$$loop"; }; \
		trap cleanup EXIT; \
		loop=$$(losetup -f --show -P "$$1"); n=0; \
		while [ ! -b "$${loop}p1" ] && [ $$n -lt 50 ]; do \
			sleep 0.1; n=$$((n + 1)); done; \
		mkfs.vfat -F 32 -n SWMINSTALL "$${loop}p1" >/dev/null; \
		mnt=$$(mktemp -d /var/tmp/swm-media.XXXXXX); \
		mount "$${loop}p1" "$$mnt"; \
		install -d "$$mnt/EFI/BOOT"; \
		cp "$$2" "$$mnt/EFI/BOOT/BOOTX64.EFI"; \
		cat > "$$mnt/installer.signed"; sync' \
	    sh $@.tmp $(BUILDDIR)/swmstub/swminstall.efi
	mv $@.tmp $@
	@echo "install-media: done -> $@"
# Its digest beside it, by its own name: sha256sum -c in its directory
# checks a copy fetched elsewhere.
$(MEDIA_OUT).sha256: $(MEDIA_OUT)
	cd $(dir $<) && sha256sum $(notdir $<) > $(notdir $@)

# The build host's packages (manifest_of /), written only when they
# change: an input of the image, so an image and its manifest name the
# host they were made on.  A make started on objects of another host
# keeps them; an official build starts from an empty BUILDDIR
# (doc/building.md, "Manifest").  Read again only when the host's package
# database is (a query a package, a thousand on a build host, is seconds
# a make): its stamp the database's time, the manifest its bytes.
# The manifest gone, its stamp is made again too.  A host with no
# database has no input for the stamp, and no xbps-query to make the
# manifest with: its first make stops there.
HOST_MANIFEST_STAMP = $(HOST_MANIFEST).stamp
$(HOST_MANIFEST_STAMP): $(wildcard /var/db/xbps/pkgdb-*.plist) \
    $(if $(wildcard $(HOST_MANIFEST)),,FORCE)
	@mkdir -p $(@D)
	@$(call manifest_of,/) > $(HOST_MANIFEST).new
	@$(call manifest_whole,$(HOST_MANIFEST).new,xbps-query -l | wc -l,the \
	    build host) || { rm -f $(HOST_MANIFEST).new; exit 1; }
	@if cmp -s $(HOST_MANIFEST).new $(HOST_MANIFEST); then \
	    rm -f $(HOST_MANIFEST).new; else \
	    mv $(HOST_MANIFEST).new $(HOST_MANIFEST); fi
	@touch $@
$(HOST_MANIFEST): $(HOST_MANIFEST_STAMP) ;

# $(call manifest_whole,file,count command,name): the file holds one
# "pkgver sha256" line for each package the count command counts, and
# no other line; false when it does not.
manifest_whole = n=$$($(2)); [ "$$n" -gt 0 ] && \
	[ "$$(wc -l < $(1))" -eq "$$n" ] && \
	[ "$$(grep -cE '^[^ ]+ [0-9a-f]{64}$$' $(1))" -eq "$$n" ] || \
	{ echo "media: $(strip $(3)): not each of its packages with" \
	"a digest" >&2; false; }

# The media's manifest (doc/building.md, "Manifest"): what the image was
# built from that the commit does not hold, so that a build is known
# and can be made again.  The version, the commit and whether the tree
# was clean; the Void mirror; the three public keys by sha256; the
# upstream pins; each package of the build host, the musl root, the
# glibc root and the live system, by pkgver and its .xbps's sha256 (the
# mirror's signed index gave it: manifest_of), each list whole; the
# release's files by sha256.  Each [section] in one order, each list
# sorted, so two builds from the same inputs give the same manifest.
# A key directory that is a release's (no not-a-release) signs no media
# of a dirty tree: what it ships must be a commit's.  The key lines name
# the keys; they are no reason to trust them.
MEDIA_PINS = kernel/upstream kernel/nvidia/upstream bin/swm-wl/upstream
MEDIA_REL_SUMS = swmstub.efi swmstub.signed dom0.signed kernels/index \
	kernels/index.sig repo/$(WORLD_ARCH)-repodata
ifeq ($(RELEASE_KEY),test)
MANIFEST_PUBS = regress/signify/test-release.pub \
	regress/signify/test-installer.pub $(KERNEL_PUB)
MANIFEST_SEC = regress/signify/test-installer.sec
else
MANIFEST_PUBS = $(RELEASE_KEY)/release.pub $(RELEASE_KEY)/installer.pub \
	$(KERNEL_PUB)
MANIFEST_SEC = $(INSTALLER_SEC)
endif
MANIFEST_PUB = $(word 2,$(MANIFEST_PUBS))
MANIFEST_REAL = $(if $(filter-out test,$(RELEASE_KEY)),$(if \
	$(RELEASE_PK_NOTREL),,1))
$(MEDIA_MANIFEST): $(MEDIA_OUT) $(VERSION_FILE) $(MEDIA_PINS) \
    $(MUSL_MANIFEST) $(GLIBC_MANIFEST) $(LIVE)/.base $(HOST_MANIFEST) \
    $(MANIFEST_PUBS) $(RELEASE_FILES)
	rm -f $@.tmp $@.live
	@c=$$(git rev-parse HEAD) && printf '%s\n' "$$c" | \
	    grep -qxE '[0-9a-f]{40}' || { echo "media: no commit: git" \
	    "rev-parse HEAD said '$$c'" >&2; exit 1; }
	@s=$$(git status --porcelain) || { echo "media: git status" \
	    "failed" >&2; exit 1; }; [ -z "$$s" ] || [ -z '$(MANIFEST_REAL)' ] \
	    || { echo "media: a release key signs no dirty tree's media:" \
	    "commit, or build with a not-a-release key" >&2; exit 1; }
	@$(call manifest_whole,$(MUSL_MANIFEST),wc -l < $(MUSL_MANIFEST), \
	    the musl root)
	@$(call manifest_whole,$(GLIBC_MANIFEST),wc -l < $(GLIBC_MANIFEST), \
	    the glibc root)
	@$(call manifest_of,$(LIVE)) > $@.live
	@$(call manifest_whole,$@.live,xbps-query -r $(LIVE) -l | wc -l, \
	    the live system) || { rm -f $@.live; exit 1; }
	{ printf 'version %s\n' '$(word 1,$(file <$(VERSION_FILE)))'; \
	    printf 'commit %s\n' "$$(git rev-parse HEAD)"; \
	    if [ -n "$$(git status --porcelain)" ]; then echo 'tree dirty'; \
	    else echo 'tree clean'; fi; \
	    printf 'mirror %s\n' '$(MIRROR)'; \
	    set -- release installer kernel; for k in $(MANIFEST_PUBS); do \
	    printf 'key %s %s\n' "$$1" "$$(sha256sum < $$k | cut -c1-64)"; \
	    shift; done; \
	    for p in $(MEDIA_PINS); do echo "[pins $$p]"; \
	    grep -v '^#' $$p; done; \
	    echo '[packages host]'; cat $(HOST_MANIFEST); \
	    echo '[packages musl-root]'; cat $(MUSL_MANIFEST); \
	    echo '[packages glibc-root]'; cat $(GLIBC_MANIFEST); \
	    echo '[packages live]'; cat $@.live; \
	    echo '[files release]'; \
	    (cd $(REL) && sha256sum $(MEDIA_REL_SUMS)); } > $@.tmp || \
	    { rm -f $@.tmp $@.live; exit 1; }
	rm -f $@.live
	mv $@.tmp $@

# Its signature: one signify signature, the installer key's (the stick's
# own key: the one swminstall pins, whose new pair costs a new stick and
# no reinstall), over the image's and the manifest's sha256, as BSD lines
# in the signed file (signify -e).  In the image's directory,
#     signify -C -p installer.pub -x install-media.img.SHA256.sig
# checks the signature, the image and the manifest at once.  The key
# signs two kinds of message: swmtool release sign -i signs SHA-512 of an
# SWMR header, 64 bytes (lib/libkeys/keys.c), and this a text of two BSD
# lines.  The list is longer than 64 bytes, checked, so neither signature
# is ever the other's.  Taken only when it checks under the installer
# key's public half, and only when what it signed is the list sent:
# a secret key not its half signs nothing.  TEST media
# signs with the TEST installer key, whose secret is in the tree.
$(MEDIA_SIG): $(MEDIA_OUT) $(MEDIA_MANIFEST) $(MANIFEST_PUB)
	rm -f $@.list $@.got $@.tmp
	cd $(dir $(MEDIA_OUT)) && sha256sum --tag $(notdir $(MEDIA_OUT)) \
	    $(notdir $(MEDIA_MANIFEST)) > $(abspath $@.list)
	@[ "$$(wc -c < $@.list)" -gt 64 ] || { echo "media: the signed list" \
	    "is not longer than an SWMR digest" >&2; rm -f $@.list; exit 1; }
	$(call sign_signify,installer,$(MANIFEST_SEC),$@.list,$@.tmp,-e) || \
	    { rm -f $@.list; exit 1; }
	cd $(dir $(MEDIA_OUT)) && signify -Cq -p $(abspath $(MANIFEST_PUB)) \
	    -x $(abspath $@.tmp) || { echo "media: $(if $(SCROTWMOS_SIGNER),the" \
	    "signer's installer key,$(MANIFEST_SEC)) is not the secret half" \
	    "of $(MANIFEST_PUB)" >&2; rm -f $@.list $@.tmp; false; }
	@signify -Vq -e -p $(MANIFEST_PUB) -m $@.got -x $@.tmp && \
	    cmp -s $@.got $@.list || { echo "media: the signed list is not" \
	    "the one sent" >&2; rm -f $@.list $@.got $@.tmp; exit 1; }
	rm -f $@.list $@.got
	mv $@.tmp $@
media-stamps:

# The release directory the installer lays an appliance down from
# (installer/appliance.h), in RELEASE_OUT:
#
#   swmstub.efi   the stub, built with the release key
#   swmstub.signed
#                 [sig || header || the stub], the release key's, no
#                 handoff: what swmtool update-boot puts in \EFI\BOOT, before
#                 the slots, when the loader there is not this one
#   dom0.signed   [sig || header || the host kernel with the dom0 OS]; the
#                 header's version is release/VERSION, a.b.c as keys.h
#                 packs it, its date the commit's
#   keymaps/     each layout an install may pick, compiled (SWM_KEYMAPS)
#   byol/         byol's scrotwmos tree, as swmtool fill byol copies it
#                 (mk/byol-tree.mk)
#   repo/         the worlds' own xbps repo: scrotwmd, every root's agent,
#                 and swmtool, rescue's, built with RELEASE_KEY, so updates
#                 are xbps (mk/world-repo.mk)
#   kernels/      the VM kernels, each blob <sha256>.zst, the index naming
#                 each by its digest, index.sig by the kernel key: each
#                 world's kernel store is laid from it (swmtool fill
#                 kernels)
#
# RELEASE_KEY=test signs with the TEST key (mkkeys -r, -b for the stub).  A real release
# names its key directory (lib/libkeys/release.mk) and RELEASE_SEC, the
# secret half of its release.pub: swmtool release sign signs with it, and
# asks for its passphrase when it has one.  Run as the user (the kernel's
# signify keys are the user's).  The dom0 image needs the scrotwmos
# package current (make kernel-host remakes it when it is not).  The
# header's nonce is fresh, so no two signings match.
SWM_KEYMAP_LAYOUT ?= us
# Refused before anything builds, the media's release too.
RELEASE_GOALS = $(filter release media install-media media-files \
    $(PROOF_GOALS),$(MAKECMDGOALS))
ifneq ($(RELEASE_GOALS),)
ifeq ($(RELEASE_KEY),)
$(error $(firstword $(RELEASE_GOALS)): no RELEASE_KEY: RELEASE_KEY=test \
    for the TEST keys, or RELEASE_KEY=<key directory>)
endif
ifneq ($(RELEASE_KEY),test)
ifeq ($(SCROTWMOS_SIGNER)$(wildcard $(RELEASE_SEC)),)
$(error release: RELEASE_SEC, the secret key of $(RELEASE_KEY)/release.pub)
endif
endif
ifeq ($(shell id -u),0)
$(error release: run as the user (the kernel's signify keys))
endif
ifneq ($(SWM_KEYMAP_LAYOUT),$(shell printf '%s' '$(SWM_KEYMAP_LAYOUT)' | tr -cd 'a-z0-9_-'))
$(error release: SWM_KEYMAP_LAYOUT '$(SWM_KEYMAP_LAYOUT)' is not a layout)
endif
ifeq ($(SWM_KEYMAP_LAYOUT),)
$(error release: SWM_KEYMAP_LAYOUT is empty)
endif
endif
# The signer, made before a signing and never a reason for one: a
# signing's nonce is fresh, so a signer relinked would sign the same
# image again into new bytes.
ifeq ($(RELEASE_KEY),test)
RELEASE_SIGNER = $(MKKEYS_BIN)
release_sign = env -u SWM_IMAGE_ARCH -u SWM_IMAGE_HANDOFF -u MKKEYS_OTHERKEY \
    SWM_IMAGE_VERSION=$(1) SWM_IMAGE_DATE=$(2) \
    $(MKKEYS_BIN) -$(4) $(RELEASE_OUT) $(3)
else
RELEASE_SIGNER = $(SWMTOOL_BIN)
release_sign = $(call sign_image,$(4),$(1),$(2),$(3),$(RELEASE_OUT)/$(5), \
    $(RELEASE_SEC),$(RELEASE_KEY)/release.pub,$(SWMTOOL_BIN))
endif
release: export SWM_KEYMAP_LAYOUT := $(SWM_KEYMAP_LAYOUT)
release: release-files

# The release's files, each made again only from what changed: the stub
# and the keymap copied; dom0.signed signed again when the host image, the
# version, the commit's date or the key changes (a signing's nonce is
# fresh, so an unchanged image is never signed twice); byol's tree and the
# worlds' repo when what they carry changes.  Each make reads what runs
# for a test build: a file kept from a TEST release's make is not one
# of another key's.
release-files: $(RELEASE_FILES) $(VERSION_FILE)
	@for f in swmstub.efi swmstub.signed dom0.signed keymaps/us.xkb \
	    byol/kernel/TREE byol/build/bin/swm-wl/swm-wl \
	    byol/build/static/swmtool byol/build/vmm-gfx/vmm-gfx \
	    byol/build/swmstub/byolstub.efi repo/$(WORLD_ARCH)-repodata \
	    kernels/index kernels/index.sig; do \
	    [ -s $(REL)/$$f ] || \
	    { echo "release: $$f is missing" >&2; exit 1; }; done
	@$(call no_test_build,$(RELEASE_KEY),release,$(REL_BINS))

$(REL)/swmstub.efi: $(STUB_EFI)
	@mkdir -p $(@D)
	install -m 0644 $< $@
# The layouts an install may pick (doc/design-settings.md, decision 3),
# each compiled once by mkkeymap: the installer asks one, and puts its
# file on the ESP for the stub to serve over the image's own keymap (US
# too: an image built with another layout is never an install's desktop).
# The stub's table of them (lib/libkeys/keys_layout_tab.h, committed: the
# stub and libkeys build with no xkb) must be this compile's, or a
# password is read at the boot as these keymaps do not type it.
# Made each run, kept when the files are the same: the stamp moves only
# when a layout does, so the media is not made again for nothing.
SWM_KEYMAPS ?= us gb de fr es it nl pt se no dk fi be ch br
$(REL)/keymaps/.made: $(KOUT)/mkkeymap lib/libkeys/keys_layout_tab.h \
    release-stamps
	@for l in $(SWM_KEYMAPS); do \
	    case $$l in '' | *[!a-z0-9_-]*) echo "release: '$$l' is not" \
	    "a layout" >&2; exit 1 ;; esac; done
	@$(KOUT)/mkkeymap -t $(SWM_KEYMAPS) | \
	    cmp -s - lib/libkeys/keys_layout_tab.h || \
	    { echo "release: lib/libkeys/keys_layout_tab.h is not these" \
	    "layouts' (mkkeymap -t $(SWM_KEYMAPS)): make it again" >&2; \
	    exit 1; }
	rm -rf $(@D).tmp
	mkdir -p $(@D).tmp
	for l in $(SWM_KEYMAPS); do \
	    $(KOUT)/mkkeymap $$l > $(@D).tmp/$$l.xkb && \
	    [ -s $(@D).tmp/$$l.xkb ] || \
	    { echo "release: mkkeymap $$l failed" >&2; exit 1; }; done
	@if [ -e $@ ] && diff -r -x .made $(@D) $(@D).tmp > /dev/null; then \
	    rm -rf $(@D).tmp; else rm -rf $(@D) && mv $(@D).tmp $(@D) && \
	    touch $@; fi
# What a signing says besides the image: the version, the commit's date,
# the key.
$(REL)/.sign: release-stamps
	@mkdir -p $(@D)
	@v="$$(cat release/VERSION) $$(git log -1 --format=%ct) $(abspath \
	    $(RELEASE_KEY))"; printf '%s\n' "$$v" | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' "$$v" > $@
$(REL)/dom0.signed: $(call KBLOB,host) $(REL)/.sign | $(RELEASE_SIGNER)
	rm -f $@
	$(call release_sign,$$(cut -d' ' -f1 $(REL)/.sign),$$(cut -d' ' -f2 \
	    $(REL)/.sign),$<,r,dom0.signed)
# The stub signed as the release's: the same version and date as
# dom0.signed, which swmtool update-boot holds the two to.
$(REL)/swmstub.signed: $(STUB_EFI) $(REL)/.sign | $(RELEASE_SIGNER)
	rm -f $@
	$(call release_sign,$$(cut -d' ' -f1 $(REL)/.sign),$$(cut -d' ' -f2 \
	    $(REL)/.sign),$<,b,swmstub.signed)
# byol's tree: what byol_tree copies.  The kernel index whole, so after
# every flavor that writes a line in it.
BYOL_INPUTS = mk/byol-tree.mk $(BYOL_SIZES_SET) $(VM_KDONE) \
	$(call KDONE,host) $(call KBLOB,guest-std) \
	$(call byol_from,$(call byol_take,$(BUILDDIR),$(MUSL_GFX)))
$(REL)/byol/.made: $(BYOL_INPUTS)
	$(call byol_tree,$(REL)/byol,$(BUILDDIR),$(MUSL_GFX))
	touch $@
# The VM kernels a world's kernel store is laid from (swmtool fill kernels,
# installer/kernels.c): each flavor's blob, the first line of its name in
# the kernel index, zstd-compressed as <sha256>.zst; an index of those
# lines, each naming its blob by its digest, as the store holds it; its
# signature, by the kernel key as the build's index is.  Made beside and
# checked before it replaces the one there: each blob unpacked again and
# every flavor verified from the index as the launcher will
# (swmtool kernel-verify).  index.sig is made last.
$(REL)/kernels/index.sig: $(VM_KDONE) $(KVERIFY_SRCS) $(KPIN) | \
    $(SWMTOOL_BIN)
	@mkdir -p $(REL)
	rm -rf $(REL)/kernels.new $(REL)/kernels.check
	mkdir -p $(REL)/kernels.new $(REL)/kernels.check
	$(VM_LINES) > $(REL)/kernels.new/lines
	@[ $$(wc -l < $(REL)/kernels.new/lines) -eq $(words $(VM_FLAVORS)) ] || \
	    { echo "release: not every one of $(VM_FLAVORS) in" \
	    "$(KOUT)/index" >&2; exit 1; }
	while read -r f v s n; do \
		printf '%s %s %s %s\n' $$f $$v $$s $$s >> \
		    $(REL)/kernels.new/index; \
		[ -f $(REL)/kernels.new/$$s.zst ] || zstd -q \
		    $(KOUT)/$$n -o $(REL)/kernels.new/$$s.zst || exit 1; \
		zstd -dqf $(REL)/kernels.new/$$s.zst \
		    -o $(REL)/kernels.check/$$s || exit 1; \
	done < $(REL)/kernels.new/lines
	rm $(REL)/kernels.new/lines
	$(call ksign,$(REL)/kernels.new/index,$(REL)/kernels.new/index.sig)
	cp $(REL)/kernels.new/index $(REL)/kernels.new/index.sig \
	    $(REL)/kernels.check/
	for f in $(VM_FLAVORS); do \
		$(KVERIFY) $$f $(REL)/kernels.check \
		    >/dev/null || { echo "release: the kernels' $$f does not" \
		    "verify" >&2; exit 1; }; \
	done
	rm -rf $(REL)/kernels.check $(REL)/kernels
	mv $(REL)/kernels.new $(REL)/kernels
# The worlds' repo: the agent and the static swmtool, versioned by the
# commit count and SWM_PKG_REV.
$(REL)/.repo: release-stamps
	@mkdir -p $(@D)
	@c=$$(git rev-list --count HEAD) && [ -n "$$c" ] || { echo "release:" \
	    "no commit count from git: no version for the worlds' repo" >&2; \
	    exit 1; }; v="$$c $(or $(SWM_PKG_REV),1)"; \
	    printf '%s\n' "$$v" | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' "$$v" > $@
$(REL)/repo/$(WORLD_ARCH)-repodata: mk/world-repo.mk \
    $(BUILDDIR)/agent/scrotwmd $(SWMTOOL_STATIC) $(REL)/.repo
	$(call world_repo,$(@D),$(word 2,$^),$(word 3,$^),$(word 4,$^))
release-stamps:

# A machine slot: $(1) run holding one of the box's PROOF_SLOTS, a lock
# file each, by default as many as its memory holds machines of 6 GiB
# (6.5 with qemu's own) beside 2 GiB of its own.  A command waits,
# said once, until one is free; the lock goes with the command.
# A slot is the box's, not a run's: runs from other checkouts share them.
ifeq ($(origin PROOF_SLOTS),undefined)
PROOF_SLOTS := $(shell awk '/^MemTotal:/ { k = int(($$2 / 1048576 - 2) / \
	6.5); print (k < 1 ? 1 : k) }' /proc/meminfo)
endif
export PROOF_SLOTS
PROOF_SLOT_DIR = /var/tmp/swm-proof-slots
define proof_slot
case '$(PROOF_SLOTS)' in '' | *[!0-9]* | 0) \
	echo "proof: PROOF_SLOTS '$(PROOF_SLOTS)': a whole number, 1 or more" >&2; \
	exit 2 ;; \
esac; \
mkdir -p $(PROOF_SLOT_DIR) || exit 1; \
chmod 1777 $(PROOF_SLOT_DIR) 2> /dev/null; \
take() { \
	i=1; \
	while [ $$i -le $(PROOF_SLOTS) ]; do \
		exec 9>> $(PROOF_SLOT_DIR)/$$i && flock -n 9 && return 0; \
		exec 9>&-; \
		i=$$((i + 1)); \
	done; \
	return 1; \
}; \
said=; \
until take; do \
	[ -n "$$said" ] || echo "proof: all $(PROOF_SLOTS) slots taken:" \
	    "waiting ($@)" >&2; \
	said=1; \
	sleep 2; \
done; \
$(1)
endef

# The media proven in qemu, three parts: its screens, an install onto a
# disk and every world booted off it (verify-appliance-usb), its own legs
# at once on copies of the disk, and the installs that must fail and
# write no loader.  Each runs to its end whatever another does (-k), at
# once under -j, each machine in a slot.  A part is its own goal too
# (make check-appliance-negative); its output is
# build/check-appliance/<part>.log, said when it ends.  swmtool and
# swm-vmm on the host: the time travel leg makes its backup place there,
# as rescue does, and reads each hour back off it.
CHECK_APPLIANCE_LOG = $(BUILDDIR)/check-appliance
check-appliance-media = $(MAKE) -k media-shots
check-appliance-install = $(MAKE) -k proof-stages
check-appliance-negative = $(MAKE) -k negative-legs
check-appliance-web = $(MAKE) -k web-legs
check-appliance-wifi = $(MAKE) -k wifi-legs
check-appliance.goal = appliance-tools netplace-vm
check-appliance-tools.goal = $(check-appliance.goal)
check-appliance.needs = media all vmm
check-appliance-tools: regress-tools $(check-appliance.needs)
	$(REGRESS)
$(CHECK_APPLIANCE_PARTS) $(CHECK_APPLIANCE_APART): check-appliance-tools
	@mkdir -p $(CHECK_APPLIANCE_LOG)
	@l=$(CHECK_APPLIANCE_LOG)/$(@:check-appliance-%=%).log; \
	    s=$$(date +%s); ( $($@) ) > $$l 2>&1; rc=$$?; cat $$l; \
	    t=$$(( $$(date +%s) - s )); if [ $$rc -eq 0 ]; then echo \
	    "check-appliance: $(@:check-appliance-%=%) PASS in $$t s"; else \
	    echo "check-appliance: $(@:check-appliance-%=%) FAILED in $$t s" \
	    "(see $$l)"; fi; exit $$rc
check-appliance: check-appliance-tools
	@echo "check-appliance: $(CHECK_APPLIANCE_PARTS:check-appliance-%=%)," \
	    "logs in $(CHECK_APPLIANCE_LOG)"
	@$(MAKE) -k $(CHECK_APPLIANCE_PARTS) && echo "check-appliance: ALL PASS"

# The install proof alone (mk/proof.mk), on what it runs made first, as
# check-appliance makes it: the media, the tree, swm-vmm and its tools
# in regress; then its stages, a make of their own after the tools.  Its
# settings are make's: make install-proof BASE=byol, PHASE2=0, UPDATE=1,
# STICK=1, DISK_GB=N.  The installed disk stays,
# build/install-proof/w/target.img, for the suites that boot one.
include mk/proof.mk
# What two parts' makes would each write (the install's stages and the
# negative legs both take the passwords), written first by this make:
# two writers of one file, each its own $@.tmp then mv, lose it.
$(CHECK_APPLIANCE_PARTS) $(CHECK_APPLIANCE_APART): $(PW)/proof.set $(PW)/pw
install-proof.goal = $(check-appliance.goal)
install-proof.needs = media all vmm
install-proof:
	$(REGRESS)
	$(MAKE) -k proof-stages

# The whole ladder in one word: build everything, and every suite this
# box can run, at once; each suite's output whole as it ends (-O).
# FAIL_ON_SKIP=1 turns any skipped leg into a failure.
CHECK_ALL = all vmm test check-fuzz check-tsan check-build check-gpu-ids check-e2e check-x11 check-wl check-x11-e2e check-root check-ns check-seat check-kernel check-vm check-backup-vm check-gfx check-container check-compositor-e2e check-install check-boot check-stub kernel-host check-hostboot
check-all: $(CHECK_ALL)

# Each suite is a make of regress/Makefile of its own (REGRESS), after
# its needs, at once with the run's others; one whose recipe is its own
# (SUITES_OWN) runs it there.  Their tools are made first, the run's in
# one make of regress/Makefile (regress-tools, TOOLS_ONLY): two makes of
# one tree would each make a tool both suites run, one file written by
# two compilers at once.  The suites' makes find them made.  The tools
# wait for what they are built from (REGRESS_TOOL_NEEDS) and for the
# run's build of the tree (all, vmm), which the suites run, a need or a
# goal; a kernel, a dom0 or the media only the suites that boot them
# wait for.  They wait for the libraries too: a suite's make makes each
# archive it links (regress/Makefile), and finds it made, not written
# by two makes at once.  A check-ta leg needs what check-ta does.
# Under -k a tool that fails stops only its suites: the tools' make
# makes all it can and its failure is ignored, and a suite whose tool it
# did not make makes it again in its own make, and fails there.  A need
# that fails stops them all: the one make of the tools waits for every
# suite's needs.
REGRESS_SUITES = test check-x11 check-wl check-e2e check-compositor-e2e \
    check-x11-e2e check-container check-ns check-seat check-root \
    check-build check-backup-vm check-months check-vm check-vm-dmabuf \
    check-sleep-resume check-power-off check-handoff check-vm-switch \
    check-vm-switch-nics check-fuzz check-tsan check-kernel check-install \
    check-boot \
    check-keys check-session check-installer check-ta check-stub \
    check-hostboot check-appliance install-proof \
    $(if $(KX86),check-gfx-fuzz)
SUITES_OWN = check-handoff check-kernel check-gfx-fuzz check-appliance \
    install-proof
REGRESS_TOOL_NEEDS = all libswm libbus libsession libcompat libkeys swmtool \
    swm-ntp scrotwmd swm-wl swm-x11 swm-web vmm $(TEST_STUBS)
REGRESS_ARGS = BUILDDIR=$(BUILDDIR) ROOTFS=$(ROOTFS) MUSLROOT="$(MUSLROOT)" \
    IMG=$(IMG) L1KERNEL=$(abspath $(NEST_L1)) MUSL_WL_TEST=$(MUSL_WL_TEST) \
    TEST_STUB=$(TEST_STUB)
REGRESS = cd regress && $(MAKE) $(REGRESS_ARGS) $(or $($@.goal),$@)
RUN_GOALS = $(patsubst check-all,$(CHECK_ALL),$(MAKECMDGOALS))
RUN_SUITES = $(filter $(REGRESS_SUITES) check-ta-%,$(RUN_GOALS))
RUN_NEEDS = $(foreach s,$(RUN_SUITES), \
    $($(patsubst check-ta-%,check-ta,$(s)).needs))
KEEP_GOING = $(findstring k,$(firstword -$(MAKEFLAGS)))
regress-tools: $(filter $(REGRESS_TOOL_NEEDS),$(RUN_NEEDS) $(RUN_GOALS)) \
    $(if $(RUN_SUITES),libcompat libswm libbus libsession libtt libkeys)
	$(if $(RUN_SUITES),$(if $(KEEP_GOING),-)cd regress && \
	    $(MAKE) $(REGRESS_ARGS) TOOLS_ONLY=1 \
	    $(sort $(foreach s,$(RUN_SUITES),$(or $($(s).goal),$(s)))))
.SECONDEXPANSION:
$(REGRESS_SUITES): regress-tools $$($$@.needs)
$(filter-out $(SUITES_OWN),$(REGRESS_SUITES)):
	$(REGRESS)
check-ta-%: regress-tools $(check-ta.needs)
	$(REGRESS)

# test_build.sh (check-build) makes guest-std's blob, its fragment and
# the agent again in place, and the static swmtool, which reads the host
# kernel's build and makes it when it has none: in a run of it, a suite
# that boots them runs after it, never while they are written, and so
# does kernel-host.
ifneq ($(filter check-build,$(RUN_GOALS)),)
check-kernel check-vm check-root check-install check-boot check-backup-vm \
    check-months check-vm-switch check-hostboot check-gfx-fuzz \
    kernel-host: | check-build
endif

regress: swm-x11
	cd bin/swm-x11/regress && unset LD_PRELOAD && $(DISPLAY_ANY) sh regress.sh

# A session's root, ROOTFS=/srv/<label> (mk/rootfs.mk: its own graph, a
# stamp for each step, outside the root), our agent made first when
# ROOTFS_AGENT names it.
rootfs: $(filter $(BUILDDIR)/agent/scrotwmd,$(abspath $(ROOTFS_AGENT)))
	$(MAKE) -f mk/rootfs.mk rootfs
# A VM session's disk from a root, VOLUME=<file> (mk/volume.mk), and a
# host kernel's initramfs for the agent, GUESTRD=<file> (mk/guestrd.mk),
# our agent made first unless GUESTRD_AGENT names another.
volume:
	$(MAKE) -f mk/volume.mk volume
guestrd: $(if $(GUESTRD_AGENT),,$(BUILDDIR)/agent/scrotwmd)
	$(MAKE) -f mk/guestrd.mk guestrd

# A recipe that fails leaves no target behind to pass for made.
.DELETE_ON_ERROR:

.PHONY: check-appliance-tools $(CHECK_APPLIANCE_PARTS) $(CHECK_APPLIANCE_APART) rootfs volume guestrd regress-tools cflags agent-swap swmtool-static check-fuzz check-tsan check-gpu-hold check-vfio check-handoff nest-l2 check-gpu-ids check-gfx-fuzz libswmhack lint-man swm-ntp agent kernel kernel-host kernel-installer kernel-lists kernel-layout kernel-inputs kernel-image vmm stub musl-root root-prefix-gone musl-pkgs-stamp musl-root-again glibc-root glibc-pkgs-stamp glibc-root-again musl-root-mirror glibc-root-mirror musl-dom0 musl-gfxvm dom0-stamp pkg release media install-media check-appliance install-proof check-sleep-resume check-power-off check-keys check-session check-installer check-ta check-kernel check-hostboot check-vm check-vm-dmabuf check-vm-switch check-vm-switch-nics check-install check-boot check-stub check-backup-vm check-months check-all check-seat check-root all libcompat libswm libbus libsession libtt libkeys swm-x11 swm-web swm-wl scrotwmd scrotwmctl swmtool ttd tt swm-exchange clean test check-x11 check-wl check-e2e check-compositor-e2e check-x11-e2e check-container check-ns regress check-build media-files media-stamps release-files release-stamps pkg-font-stamp swm-tt
