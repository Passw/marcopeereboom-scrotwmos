BUILDDIR := $(CURDIR)/build

all: libcompat libswm libbus libsession swm-x11 swm-wl swm-web scrotwmd scrotwmctl

libcompat:
	cd lib/libcompat && $(MAKE) BUILDDIR=$(BUILDDIR)

libswm:
	cd lib/libswm && $(MAKE) BUILDDIR=$(BUILDDIR)

libbus:
	cd lib/libbus && $(MAKE) BUILDDIR=$(BUILDDIR)

libsession:
	cd lib/libsession && $(MAKE) BUILDDIR=$(BUILDDIR)

swm-x11: libswm libcompat
	cd bin/swm-x11 && $(MAKE) BUILDDIR=$(BUILDDIR)

swm-web: libswm libcompat
	cd bin/swm-web && $(MAKE) BUILDDIR=$(BUILDDIR)

swm-wl: libswm libbus libsession libcompat
	cd bin/swm-wl && $(MAKE) BUILDDIR=$(BUILDDIR)

scrotwmd: libbus libcompat
	cd bin/scrotwmd && $(MAKE) BUILDDIR=$(BUILDDIR)

scrotwmctl: libbus libcompat
	cd bin/scrotwmctl && $(MAKE) BUILDDIR=$(BUILDDIR)

clean:
	rm -rf $(BUILDDIR)

test: libswm libbus libsession libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check

check-x11: swm-x11 libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-x11

check-wl: swm-wl
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-wl

check-e2e: libbus libcompat scrotwmd
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-e2e

check-compositor-e2e: swm-wl scrotwmd libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-compositor-e2e

check-x11-e2e: swm-x11
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-x11-e2e

check-container: swm-wl scrotwmd libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-container

check-ns: libsession libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-ns ROOTFS=$(ROOTFS)

kernel:
	sh scripts/mkkernel.sh

vmm:
	cd vmm && $(MAKE) BUILDDIR=$(BUILDDIR)

check-vm: swm-wl libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-vm

check-kernel: libbus libsession libcompat
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) kvm-tests
	cd regress && sh test_kernel.sh

regress: swm-x11
	cd bin/swm-x11/regress && unset LD_PRELOAD && sh regress.sh

.PHONY: kernel vmm check-kernel check-vm all libcompat libswm libbus libsession swm-x11 swm-web swm-wl scrotwmd scrotwmctl clean test check-x11 check-wl check-e2e check-compositor-e2e check-x11-e2e check-container check-ns regress
