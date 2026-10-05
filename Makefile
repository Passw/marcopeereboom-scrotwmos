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
# run are built in their root (musl-dom0).
check-root: libswm libbus libsession libcompat libkeys agent swm-ntp swm-wl scrotwmd
	$(MAKE) musl-dom0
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

check-vm-switch: scrotwmd libcompat libsession musl-dom0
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

# --- the musl dom0 ----------------------------------------------------------
#
# The dom0 is musl.  Its build root is a Void musl chroot in MUSLROOT (give
# each worker its own: two builds in one root swap binaries under each
# other), with the toolchain, and in it the static wlroots/libinput prefix
# mkagent builds (MKAGENT_FLAVOR=dom0, bin/swm-wl/upstream's pins).  In the
# root, against that prefix, the static swm-wl and swm-vmm; then the
# scrotwmos package, which carries them, their data and the signed guest
# kernels.  The root is root's: xbps-install -r, chroot and the bind mounts
# run under sudo -n.  MIRROR is where Void's packages come from; the host's
# repo keys are the only ones trusted.
MUSLROOT ?= $(HOME)/musl-dev
MIRROR ?= https://repo-fastly.voidlinux.org/current
MUSL_ARCH = x86_64-musl
MUSL_BD = /muslbuild
MUSLBUILD = $(MUSLROOT)$(MUSL_BD)
# Each step's stamp is its last act: a step that fails part way leaves
# none, and is made again.
MUSL_ROOT_DONE = $(MUSLROOT)/.root-done
MUSL_PKGS_STAMP = $(MUSLROOT)/.root-pkgs
MUSL_PREFIX_DONE = $(MUSLBUILD)/dom0/.prefix-done
MUSL_WL = $(MUSLBUILD)/bin/swm-wl/dom0/swm-wl
MUSL_VMM = $(MUSLBUILD)/vmm/swm-vmm

# $(1), run as root in the musl root, this tree at /scrotwmos and the
# kernel's /dev, /proc and /sys bound in, as the build has always had
# them.  Each bind is made private, so nothing mounted under it reaches
# the host.  The trap is armed before the first bind and each bind noted
# as it is made, so a failure part way unbinds them all: a bind of the
# live tree left behind would let the next root operation write through it
# into the checkout.  A bind already there is a crashed run's, refused,
# never built against.  LD_PRELOAD off: spectrwm's libswmhack must not
# ride into the build.
musl_chroot = sudo -n sh -euc ' \
	mounted=; \
	cleanup() { for m in $$mounted; do umount "$$m" 2>/dev/null || \
	    umount -l "$$m" 2>/dev/null || :; done; }; \
	trap cleanup EXIT INT TERM; \
	for p in "$$2:/scrotwmos" /dev:/dev /proc:/proc /sys:/sys; do \
		d="$$1$${p\#*:}"; \
		mkdir -p "$$d"; \
		! mountpoint -q "$$d" || { echo "$$d is mounted: a stale" \
		    "bind, clear it first" >&2; exit 1; }; \
		mount --bind "$${p%:*}" "$$d"; \
		mounted="$$d $$mounted"; \
		mount --make-private "$$d"; \
	done; \
	chroot "$$1" /bin/sh -euc "unset LD_PRELOAD; cd /scrotwmos; $$3"' \
	sh $(MUSLROOT) $(CURDIR) '$(1)'

# The root: the toolchain, and the build deps of mkagent's musl stack (the
# stack itself is built from source into the prefix).  base-files lays the
# /bin, /lib and /sbin links: without it a fresh root has no /bin/sh to
# chroot into.  No eudev-libudev-devel: libudev is libudev-zero, built
# static into the prefix, and without the host's libudev.pc libinput and
# wlroots fail loud when it is missing instead of linking the dynamic one.
# Made again when the list changes (its stamp holds it); remove MUSLROOT,
# as root, to start from nothing.
MUSL_PKGS = base-files base-devel bash bison coreutils curl dash \
	expat-devel findutils grep gzip hwids libffi-devel meson ninja pkgconf \
	python3 sed tar wayland-protocols which xz
$(MUSL_PKGS_STAMP): musl-pkgs-stamp
	@printf '%s\n' '$(MUSL_PKGS)' | cmp -s - $@ 2>/dev/null || \
	    { sudo -n install -d $(MUSLROOT) && printf '%s\n' '$(MUSL_PKGS)' | \
	    sudo -n tee $@ >/dev/null; }
musl-pkgs-stamp:

$(MUSL_ROOT_DONE): $(MUSL_PKGS_STAMP)
	sudo -n rm -f $@
	sudo -n install -d $(MUSLROOT)/var/db/xbps/keys
	sudo -n cp /var/db/xbps/keys/*.plist $(MUSLROOT)/var/db/xbps/keys/
	sudo -n env XBPS_ARCH=$(MUSL_ARCH) xbps-install -y -S -r $(MUSLROOT) \
	    -R $(MIRROR)/musl -R $(MIRROR)/musl/nonfree $(MUSL_PKGS)
# The foreign root's triggers, which -r skips, that the toolchain needs.
	sudo -n env XBPS_ARCH=$(MUSL_ARCH) xbps-reconfigure -r $(MUSLROOT) \
	    -f base-files 2>/dev/null || :
	sudo -n chroot $(MUSLROOT) /usr/bin/ldconfig 2>/dev/null || :
	test -x $(MUSLROOT)/usr/bin/gcc
	sudo -n touch $@

# mkagent fetches its sources from inside the root: the host's resolver,
# or no name resolves there.  mkagent keeps its own stamp of what it built;
# this one says it ran to its end.
MUSL_AGENT = MKAGENT_FLAVOR=dom0 BUILDDIR=$(MUSL_BD) sh scripts/mkagent.sh
$(MUSL_PREFIX_DONE): $(MUSL_ROOT_DONE) scripts/mkagent.sh bin/swm-wl/upstream
	sudo -n rm -f $@
	sudo -n install -m 0644 /etc/resolv.conf $(MUSLROOT)/etc/resolv.conf
	$(call musl_chroot,$(MUSL_AGENT))
	test -x $(MUSLBUILD)/dom0/prefix/bin/wayland-scanner
	sudo -n touch $@

musl-root: $(MUSL_PREFIX_DONE)

# The static swm-wl and swm-vmm, from the sources mkkernel holds the
# package to: the C, the Makefiles, the protocol XML the headers are made
# from, ge25519_base.data (mod_ge25519.c includes it), and this Makefile.
# DOM0_DHCP: 1 (the default) builds the dom0 DHCP client in
# (lib/libsession/net_dhcp.c), 0 stubs it; its stamp rebuilds them when it
# changes.  The dom0 objects go first, so the link always reruns: make
# keys swm-wl off its objects, not off the prefix it links, and a prefix
# rebuilt (a new pin) would otherwise leave the old binary.  The chroot has
# no wayland-scanner on PATH; the prefix's is named.
DOM0_DHCP ?= 1
MUSL_MALLOC = __libc_malloc_impl|__libc_malloc|__simple_malloc|__malloc_context
DOM0_SRCS := Makefile $(shell find bin/swm-wl lib vmm -type f \( \
	-name '*.[ch]' -o -name Makefile -o -name '*.xml' -o -name '*.data' \
	-o -name '*.mk' \))
DOM0_STAMP = $(BUILDDIR)/dom0-dhcp
DOM0_BUILD = rm -f $(MUSL_BD)/lib/libsession/net_dhcp.o; \
	for l in libcompat libswm libbus libsession libkeys; do \
		make -C lib/$$l BUILDDIR=$(MUSL_BD) DOM0_DHCP=$(DOM0_DHCP); \
	done; \
	rm -rf $(MUSL_BD)/bin/swm-wl/dom0; \
	make -C bin/swm-wl static BUILDDIR=$(MUSL_BD) \
	    SCANNER=$(MUSL_BD)/dom0/prefix/bin/wayland-scanner; \
	make -C vmm clean BUILDDIR=$(MUSL_BD); \
	make -C vmm BUILDDIR=$(MUSL_BD)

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

$(MUSL_WL) $(MUSL_VMM) &: $(MUSL_PREFIX_DONE) $(DOM0_SRCS) $(DOM0_STAMP)
	$(call musl_chroot,$(DOM0_BUILD))
	@$(call dom0_static,$(MUSL_WL),swm-wl)
	@$(call dom0_static,$(MUSL_VMM),swm-vmm)
# The DHCP client is in swm-wl exactly when DOM0_DHCP says (net_dhcp_parse
# is extern only in a DHCP build); nm must read its symbols, or an absence
# would prove nothing.
	@nm $(MUSL_WL) | grep -q ' T main$$' || \
	    { echo "nm cannot read swm-wl's symbols" >&2; exit 1; }
	@d=0; ! nm $(MUSL_WL) | grep -q ' T net_dhcp_parse$$' || d=1; \
	    [ $$d = $(DOM0_DHCP) ] || { echo "swm-wl has the DHCP client:" \
	    "$$d, DOM0_DHCP=$(DOM0_DHCP)" >&2; exit 1; }
# The VMM's filter kills it on mmap: its heap is the brk heap, and musl's
# allocator, which maps, is not in it at all.
	@! nm $(MUSL_VMM) | grep -qE ' ($(MUSL_MALLOC))$$' || \
	    { echo "swm-vmm links musl's allocator: it would map" >&2; exit 1; }
	@nm $(MUSL_VMM) | grep -q ' T brk_morecore$$' || \
	    { echo "swm-vmm is not on the brk heap" >&2; exit 1; }
# Built as root in the chroot; check-vm-switch runs swm-vmm as the user.
	sudo -n chmod 0755 $(MUSL_WL) $(MUSL_VMM)

musl-dom0: $(MUSL_WL) $(MUSL_VMM)

# The scrotwmos package, in the local repo $(PKGREPO) (mkkernel -f host
# extracts it as the dom0's root): no dependencies.  It carries the static
# swm-wl and swm-vmm, stripped; the default dom0 config; the bar font,
# straight from terminus-font's .xbps (all of Terminus' .otb, so bar_font
# can pick any size), not the package and what it would drag; libinput's
# device quirks from the prefix (the static build's compiled default is
# the build tree, not there on the appliance); and the tree a VM's kernel
# is found and verified in, as the launcher walks up to it from swm-wl
# (kernel-verify.sh, the marker; kernel.pub; the signed index and the
# guest-std and netvm blobs), verified here as the launcher will.  Its
# version is the commit count, so a newer build wins xbps' compare (that is
# what makes xbps-install -u an update).  The tree is held to the dom0's
# two programs (dom0-payload.sh) before it is packed, and the repo keeps
# one scrotwmos.  Run after make kernel (make media does): the blobs it
# depends on are read from the kernel index when make starts.
PKGREPO = $(BUILDDIR)/pkg
PKG_STAMP = $(PKGREPO)/scrotwmos.stamp
PKG_STAGE = $(BUILDDIR)/pkg-stage
PKG_CACHE = $(BUILDDIR)/pkg-cache
PKG_COUNT := $(shell git rev-list --count HEAD 2>/dev/null)
PKGVER = scrotwmos-0.$(PKG_COUNT)_1
PKG_BLOBS := $(addprefix $(BUILDDIR)/kernel/,$(shell awk \
	'($$1 == "guest-std" || $$1 == "netvm") && !s[$$1]++ { print $$4 }' \
	$(BUILDDIR)/kernel/index 2>/dev/null))
PKG_KT = $(PKG_STAGE)/usr/local
PKG_DESC = scrotwmos dom0 (fully-static swm-wl and swm-vmm, self-contained)

$(PKG_STAMP): $(MUSL_WL) $(MUSL_VMM) $(PKG_BLOBS) scripts/kernel-verify.sh \
    kernel/keys/kernel.pub scripts/appliance/dom0.conf \
    scripts/appliance/dom0-payload.sh
	@case '$(PKG_COUNT)' in '' | *[!0-9]*) echo "pkg: no commit count" \
	    "from git: no version for the package" >&2; exit 1 ;; esac
	@[ $(words $(PKG_BLOBS)) -eq 2 ] || { echo "pkg: no guest-std and" \
	    "netvm blobs in $(BUILDDIR)/kernel (make kernel)" >&2; exit 1; }
	rm -rf $(PKG_STAGE) $(PKG_CACHE)
	install -D -m 0755 $(MUSL_WL) $(PKG_KT)/bin/swm-wl
	strip --strip-all $(PKG_KT)/bin/swm-wl
	install -D -m 0755 $(MUSL_VMM) $(PKG_KT)/bin/swm-vmm
	strip --strip-all $(PKG_KT)/bin/swm-vmm
	install -D -m 0644 scripts/kernel-verify.sh \
	    $(PKG_KT)/scripts/kernel-verify.sh
	install -D -m 0644 kernel/keys/kernel.pub \
	    $(PKG_KT)/kernel/keys/kernel.pub
	for f in index index.sig $(notdir $(PKG_BLOBS)); do \
		install -D -m 0644 $(BUILDDIR)/kernel/$$f \
		    $(PKG_KT)/build/kernel/$$f || exit 1; \
	done
	for f in guest-std netvm; do \
		sh $(PKG_KT)/scripts/kernel-verify.sh $$f \
		    $(PKG_KT)/build/kernel >/dev/null || { echo "pkg: the" \
		    "packed $$f tree does not verify" >&2; exit 1; }; \
	done
# Downloaded into a private root, so xbps writes its metadata there and
# uses only the musl repos named, not the host's.
	install -d $(PKG_CACHE)/var/db/xbps/keys
	cp /var/db/xbps/keys/*.plist $(PKG_CACHE)/var/db/xbps/keys/
	XBPS_ARCH=$(MUSL_ARCH) xbps-install -y -S -r $(PKG_CACHE) \
	    -c $(PKG_CACHE)/pkgs -D -R $(MIRROR)/musl \
	    -R $(MIRROR)/musl/nonfree terminus-font >/dev/null
	zstd -dcq $(PKG_CACHE)/pkgs/terminus-font-*.xbps | \
	    tar -C $(PKG_STAGE) -xf - ./usr/share/fonts/terminus
	test -e $(PKG_STAGE)/usr/share/fonts/terminus/ter-u16n.otb
	install -d -m 0755 $(PKG_STAGE)/usr/share/libinput
	cp $(MUSLBUILD)/dom0/prefix/share/libinput/*.quirks \
	    $(PKG_STAGE)/usr/share/libinput/
	install -D -m 0644 scripts/appliance/dom0.conf \
	    $(PKG_STAGE)/etc/scrotwmos/dom0.conf
	. scripts/appliance/dom0-payload.sh && \
	    why=$$(dom0_payload_why $(PKG_STAGE) package) || \
	    { echo "pkg: refused: $$why" >&2; exit 1; }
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
	rm -rf $(PKG_STAGE) $(PKG_CACHE)
	touch $@

pkg: $(PKG_STAMP)

# The appliance from this tree (doc/building.md): the scrotwmos package
# (make pkg, after the kernels it carries), the signed release, then the
# install media.  sudo -n: the media build loop-mounts.  RELEASE_KEY,
# RELEASE_SEC and INSTALLER_SEC as make release and mk-install-media.sh
# take them; the TEST keys when RELEASE_KEY is not given.
MEDIA_KEY = $(or $(RELEASE_KEY),test)
media: all vmm swmtool kernel
	$(MAKE) pkg
	$(MAKE) RELEASE_KEY=$(MEDIA_KEY) release
	$(MAKE) RELEASE_KEY=$(MEDIA_KEY) install-media

# The install media alone, from the release make release made.
install-media:
	sudo -n -E env MIRROR="$(MIRROR)" MUSLROOT="$(MUSLROOT)" \
	    RELEASE_KEY="$(MEDIA_KEY)" INSTALLER_SEC="$(INSTALLER_SEC)" \
	    sh scripts/appliance/mk-install-media.sh

# The release directory the installer lays an appliance down from
# (installer/appliance.h), in RELEASE_OUT:
#
#   swmstub.efi   the stub, built with the release key
#   dom0.signed   [sig || header || the host kernel with the dom0 OS]; the
#                 header's version is release/VERSION, a.b.c as keys.h
#                 packs it, its date the commit's
#   keymap        the layout baked into that image (SWM_KEYMAP_LAYOUT)
#   scrotwmd      the static session agent
#   byol/         byol's scrotwmos tree, as swmtool fill byol copies it
#                 (mk-byol-tree.sh)
#
# RELEASE_KEY=test signs with the TEST key (mkkeys -r).  A real release
# names its key directory (lib/libkeys/release.mk) and RELEASE_SEC, the
# secret half of its release.pub: swmtool release sign signs with it, and
# asks for its passphrase when it has one.  Run as the user (the kernel's
# signify keys are the user's).  The dom0 image needs the scrotwmos
# package current (mkkernel says how to rebuild it when it is not).  The
# header's nonce is fresh, so no two signings match.
RELEASE_OUT ?= $(BUILDDIR)/release
SWM_KEYMAP_LAYOUT ?= us
# Refused before anything builds.
ifneq ($(filter release,$(MAKECMDGOALS)),)
ifeq ($(RELEASE_KEY),)
$(error release: RELEASE_KEY=test, or the key directory)
endif
ifneq ($(RELEASE_KEY),test)
ifeq ($(wildcard $(RELEASE_SEC)),)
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
ifeq ($(RELEASE_KEY),test)
release_sign = env -u SWM_IMAGE_ARCH -u SWM_IMAGE_HANDOFF -u MKKEYS_OTHERKEY \
    SWM_IMAGE_VERSION=$(1) SWM_IMAGE_DATE=$(2) \
    $(BUILDDIR)/regress/mkkeys -r $(RELEASE_OUT) $(3)
else
release_sign = $(BUILDDIR)/installer/swmtool release sign -r \
    -s $(RELEASE_SEC) -p $(RELEASE_KEY)/release.pub -v $(1) -d $(2) \
    -o $(RELEASE_OUT)/dom0.signed $(3)
endif
release: export SWM_KEYMAP_LAYOUT := $(SWM_KEYMAP_LAYOUT)
release: all vmm kernel stub swmtool agent kernel-host
ifeq ($(RELEASE_KEY),test)
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) $(BUILDDIR)/regress/mkkeys
endif
	img=$$(awk '$$1 == "host" { print $$4; exit }' $(BUILDDIR)/kernel/index) && \
	[ -n "$$img" ] && [ -f "$(BUILDDIR)/kernel/$$img" ] || \
	    { echo "release: no host image indexed" >&2; exit 1; }; \
	date=$$(git log -1 --format=%ct) || \
	    { echo "release: no commit date" >&2; exit 1; }; \
	rm -rf $(RELEASE_OUT) && mkdir -p $(RELEASE_OUT) && \
	install -m 0644 $(BUILDDIR)/swmstub/swmstub.efi $(RELEASE_OUT)/swmstub.efi && \
	install -m 0755 $(BUILDDIR)/agent/scrotwmd $(RELEASE_OUT)/scrotwmd && \
	printf '%s\n' "$(SWM_KEYMAP_LAYOUT)" > $(RELEASE_OUT)/keymap && \
	$(call release_sign,$$(cat release/VERSION),$$date,$(BUILDDIR)/kernel/$$img)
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
# A recipe that fails leaves no target behind to pass for made.
.DELETE_ON_ERROR:

.PHONY: swm-ntp agent kernel kernel-host vmm stub musl-root musl-pkgs-stamp musl-dom0 dom0-stamp pkg release media install-media check-appliance check-sleep-resume check-power-off check-keys check-session check-installer check-kernel check-hostboot check-vm check-vm-switch check-install check-boot check-stub check-all check-seat check-root all libcompat libswm libbus libsession libkeys swm-x11 swm-web swm-wl scrotwmd scrotwmctl swmtool clean test check-x11 check-wl check-e2e check-compositor-e2e check-x11-e2e check-container check-ns regress
