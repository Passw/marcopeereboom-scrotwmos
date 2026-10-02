BUILDDIR := $(CURDIR)/build
# Rootfs for the container/ns suites; override for a nonstandard path.
ROOTFS ?= $(HOME)/scrotwmos-root

all: libcompat libswm libbus libsession libkeys swm-x11 swm-wl swm-web scrotwmd scrotwmctl swmtool

libcompat:
	cd lib/libcompat && $(MAKE) BUILDDIR=$(BUILDDIR)

libswm:
	cd lib/libswm && $(MAKE) BUILDDIR=$(BUILDDIR)

libbus:
	cd lib/libbus && $(MAKE) BUILDDIR=$(BUILDDIR)

libsession:
	cd lib/libsession && $(MAKE) BUILDDIR=$(BUILDDIR)

libkeys:
	cd lib/libkeys && $(MAKE) BUILDDIR=$(BUILDDIR)

swm-x11: libswm libcompat
	cd bin/swm-x11 && $(MAKE) BUILDDIR=$(BUILDDIR)

swm-web: libswm libcompat
	cd bin/swm-web && $(MAKE) BUILDDIR=$(BUILDDIR)

swm-wl: libswm libbus libsession libkeys libcompat
	cd bin/swm-wl && $(MAKE) BUILDDIR=$(BUILDDIR)

scrotwmd: libbus libcompat
	cd bin/scrotwmd && $(MAKE) BUILDDIR=$(BUILDDIR)

# The net VM's ntpd: OpenBSD's, vendored, static, for its initramfs.
swm-ntp: libsession libcompat
	cd bin/swm-ntp && $(MAKE) BUILDDIR=$(BUILDDIR)

scrotwmctl: libbus libcompat
	cd bin/scrotwmctl && $(MAKE) BUILDDIR=$(BUILDDIR)

# Host tooling: swmtool survey maps hardware to achievable isolation.
# Self-contained (libc only), so it depends on no library here.
swmtool:
	cd installer && $(MAKE) BUILDDIR=$(BUILDDIR) RELEASE_KEY=$(RELEASE_KEY)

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
stub:
	cd bin/swmstub && $(MAKE) BUILDDIR=$(BUILDDIR) RELEASE_KEY=$(RELEASE_KEY)

clean:
	rm -rf $(BUILDDIR)

test: libswm libbus libsession libcompat libkeys swmtool swm-ntp
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check

check-x11: swm-x11 libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-x11

check-wl: swm-wl scrotwmd
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-wl

check-e2e: libbus libcompat scrotwmd
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-e2e

check-compositor-e2e: swm-wl swm-x11 scrotwmd libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-compositor-e2e

check-x11-e2e: swm-x11
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-x11-e2e

check-container: swm-wl scrotwmd libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-container

check-ns: libsession libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-ns ROOTFS=$(ROOTFS)

check-seat: swm-wl libsession libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-seat

# The musl dom0 swm-wl and swm-vmm the dom0 legs and check-vm-switch
# run are built as root, in their chroot.
musl-vmm:
	sudo -n env MUSLROOT="$(MUSLROOT)" sh scripts/appliance/mk-musl-swmwl.sh

check-root: libswm libbus libsession libcompat libkeys agent swm-ntp swm-wl scrotwmd musl-vmm
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) MUSLROOT="$(MUSLROOT)" check-root

# The guest agent: scrotwmd, static, on a wlroots stack built from
# pinned sources (bin/scrotwmd/upstream).  The blob and mkguestrd's
# initramfs carry it as /init.
agent: libbus libcompat
	BUILDDIR=$(BUILDDIR) sh scripts/mkagent.sh

# Every VM's kernel: guest-std, and the net VM's (the trunk, -T).
kernel: agent swm-ntp
	sh scripts/mkkernel.sh
	sh scripts/mkkernel.sh -f netvm

# The appliance kernel: the `host` flavor -- EFISTUB PE, CONFIG_MODULES=n,
# initramfs compiled in -- that swmstub decrypts, verifies and chainloads.
# Same builder as `kernel`, the flavor is the only delta (kernel/host.fragment).
kernel-host: agent
	sh scripts/mkkernel.sh -f host

vmm:
	cd vmm && $(MAKE) BUILDDIR=$(BUILDDIR)

check-vm: swm-wl scrotwmd libcompat vmm
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-vm ROOTFS=$(ROOTFS)

check-vm-switch: scrotwmd libcompat libsession musl-vmm
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-vm-switch \
	    ROOTFS=$(ROOTFS) MUSLROOT="$(MUSLROOT)"

# F10's sleep and the switch's resume under QEMU, on a kept disk: make
# it with `make check-appliance` or `sh scripts/appliance/run-install-proof.sh`,
# with KEEP_DISK=1 DISK=<path>, then `make check-sleep-resume IMG=<path>`.
# Not in check-all: it needs that disk.
check-sleep-resume: libcompat libsession
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-sleep-resume IMG=$(IMG)

# A VM session's own end at the power button, on the same disk:
# `make check-power-off IMG=<path>`.  Not in check-all: it needs that disk.
check-power-off: libcompat libsession
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-power-off IMG=$(IMG)

check-kernel: libbus libsession libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) kvm-tests
	cd regress && sh test_kernel.sh

check-install: swmtool swm-wl vmm kernel
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-install

check-boot: swmtool scrotwmd kernel
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-boot

check-keys: libkeys
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-keys

# The session launcher's tests alone, as root; the installer's alone.
check-session: libsession libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-session

check-installer: libswm libsession libcompat libkeys swmtool
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-installer

check-stub: libkeys
	cd bin/swmstub && $(MAKE) BUILDDIR=$(BUILDDIR) RELEASE_KEY=test
	cd bin/swmstub && $(MAKE) BUILDDIR=$(BUILDDIR) RELEASE_KEY=test payload
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-stub

# The real host EFISTUB kernel boots through the stub (qemu/OVMF).
# Mirrors check-stub: builds only the cheap test stub key here; the host kernel
# is a precondition (make kernel-host), and the test skips cleanly when it is
# absent -- so this never compiles a 14M kernel just to skip on a boxless
# machine.  check-all builds kernel-host explicitly before this leg.
check-hostboot: libkeys
	cd bin/swmstub && $(MAKE) BUILDDIR=$(BUILDDIR) RELEASE_KEY=test
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-hostboot

# The appliance from this tree (doc/building.md): the static musl swm-wl
# built in MUSLROOT (a root of mk-musl-root.sh; give each worker its own,
# or two builds swap binaries under each other), the scrotwmos package,
# the signed release, then the install media, which carries the byol tree
# too (the glibc binaries, swm-vmm).  MIRROR is where Void's
# packages come from.  sudo -n: the musl build chroots, the media build
# loop-mounts.
MUSLROOT ?= $(HOME)/musl-dev
MIRROR ?= https://repo-fastly.voidlinux.org/current
media: all vmm swmtool kernel
	sudo -n env MUSLROOT="$(MUSLROOT)" sh scripts/appliance/mk-musl-swmwl.sh
	env MUSLBUILD="$(MUSLROOT)/muslbuild" MIRROR="$(MIRROR)" \
	    sh scripts/appliance/mk-scrotwmos-pkg.sh
	$(MAKE) RELEASE_KEY=test release
	sudo -n -E env MIRROR="$(MIRROR)" MUSLROOT="$(MUSLROOT)" \
	    sh scripts/appliance/mk-install-media.sh

# The release directory the installer lays an appliance down from
# (installer/appliance.h), in RELEASE_OUT:
#
#   swmstub.efi   the stub, built with the release key
#   dom0.signed   [sig || header || the host kernel with the dom0 OS] (mkkeys
#                 -r; the header's version is release/VERSION, a.b.c as
#                 keys.h packs it, its date the commit's)
#   keymap        the layout baked into that image (SWM_KEYMAP_LAYOUT)
#   scrotwmd      the static session agent
#   byol/         byol's scrotwmos tree, as swmtool fill byol copies it
#                 (mk-byol-tree.sh)
#
# The key is the TEST key: mkkeys signs with it alone, so a stub built
# with any other could not open the image.  A real release names its own
# when the signer is wired.  Run as the user (the kernel's signify keys
# are the user's).  The dom0 image needs the scrotwmos package current
# (mkkernel says how to rebuild it when it is not).  The header's nonce
# is fresh, so no two signings match.
RELEASE_OUT ?= $(BUILDDIR)/release
SWM_KEYMAP_LAYOUT ?= us
# Refused before anything builds.
ifneq ($(filter release,$(MAKECMDGOALS)),)
ifneq ($(RELEASE_KEY),test)
$(error release: RELEASE_KEY=test (the signer is not wired))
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
release: export SWM_KEYMAP_LAYOUT := $(SWM_KEYMAP_LAYOUT)
release: all vmm kernel stub agent kernel-host
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) $(BUILDDIR)/regress/mkkeys
	img=$$(awk '$$1 == "host" { print $$4; exit }' $(BUILDDIR)/kernel/index) && \
	[ -n "$$img" ] && [ -f "$(BUILDDIR)/kernel/$$img" ] || \
	    { echo "release: no host image indexed" >&2; exit 1; }; \
	date=$$(git log -1 --format=%ct) || \
	    { echo "release: no commit date" >&2; exit 1; }; \
	rm -rf $(RELEASE_OUT) && mkdir -p $(RELEASE_OUT) && \
	install -m 0644 $(BUILDDIR)/swmstub/swmstub.efi $(RELEASE_OUT)/swmstub.efi && \
	install -m 0755 $(BUILDDIR)/agent/scrotwmd $(RELEASE_OUT)/scrotwmd && \
	printf '%s\n' "$(SWM_KEYMAP_LAYOUT)" > $(RELEASE_OUT)/keymap && \
	env -u SWM_IMAGE_ARCH -u SWM_IMAGE_HANDOFF -u MKKEYS_OTHERKEY \
	    SWM_IMAGE_VERSION=$$(cat release/VERSION) SWM_IMAGE_DATE=$$date \
	    $(BUILDDIR)/regress/mkkeys -r $(RELEASE_OUT) $(BUILDDIR)/kernel/$$img
	BUILDDIR=$(BUILDDIR) sh scripts/appliance/mk-byol-tree.sh \
	    $(RELEASE_OUT)/byol
	@for f in swmstub.efi dom0.signed keymap scrotwmd \
	    byol/scripts/kernel-verify.sh byol/build/bin/swm-wl/swm-wl; do \
	    [ -s $(RELEASE_OUT)/$$f ] || \
	    { echo "release: $$f is missing" >&2; exit 1; }; done

# The media proven in qemu: its screens, an install onto a disk and every
# world booted off it (verify-appliance-usb), then the installs that must
# fail and write no loader.
check-appliance: media
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) appliance-tools
	timeout 1200 sh scripts/appliance/shot-install-media.sh
	env -u DISPLAY MIRROR="$(MIRROR)" sh scripts/appliance/run-install-proof.sh
	sh scripts/appliance/run-install-negative.sh

# The whole ladder in one word: build everything, then every suite
# this box can run, in the order the failures are cheapest to read.
# FAIL_ON_SKIP=1 turns any skipped leg into a failure.
check-all: all vmm test check-e2e check-x11 check-wl check-x11-e2e check-root check-ns check-seat check-kernel check-vm check-vm-switch check-container check-compositor-e2e check-install check-boot check-stub kernel-host check-hostboot

regress: swm-x11
	cd bin/swm-x11/regress && unset LD_PRELOAD && sh regress.sh

#
# The order in check-all is load-bearing: check-seat stops the system
# seat manager, check-vm and check-container share one rootfs and both
# take sudo, and the X and Wayland suites fight over displays.  Running
# them at once produces failures that cost an afternoon to disbelieve.
#
.NOTPARALLEL:

.PHONY: swm-ntp agent kernel kernel-host vmm musl-vmm stub release media check-appliance check-sleep-resume check-power-off check-keys check-session check-installer check-kernel check-hostboot check-vm check-vm-switch check-install check-boot check-stub check-all check-seat check-root all libcompat libswm libbus libsession libkeys swm-x11 swm-web swm-wl scrotwmd scrotwmctl swmtool clean test check-x11 check-wl check-e2e check-compositor-e2e check-x11-e2e check-container check-ns regress
