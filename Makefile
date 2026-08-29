BUILDDIR := $(CURDIR)/build

all: libswm libbus libsession swm-x11 swm-wl swm-web scrotwmd scrotwmctl

libswm:
	cd lib/libswm && $(MAKE) BUILDDIR=$(BUILDDIR)

libbus:
	cd lib/libbus && $(MAKE) BUILDDIR=$(BUILDDIR)

libsession:
	cd lib/libsession && $(MAKE) BUILDDIR=$(BUILDDIR)

swm-x11: libswm
	cd bin/swm-x11 && $(MAKE) BUILDDIR=$(BUILDDIR)

swm-web: libswm
	cd bin/swm-web && $(MAKE) BUILDDIR=$(BUILDDIR)

swm-wl: libswm libbus libsession
	cd bin/swm-wl && $(MAKE) BUILDDIR=$(BUILDDIR)

scrotwmd: libbus
	cd bin/scrotwmd && $(MAKE) BUILDDIR=$(BUILDDIR)

scrotwmctl: libbus
	cd bin/scrotwmctl && $(MAKE) BUILDDIR=$(BUILDDIR)

clean:
	rm -rf $(BUILDDIR)

test: libswm libbus libsession
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check

check-x11: swm-x11
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-x11

check-wl: swm-wl
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-wl

check-e2e: libbus scrotwmd
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-e2e

check-compositor-e2e: swm-wl scrotwmd
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-compositor-e2e

check-x11-e2e: swm-x11
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-x11-e2e

check-container: swm-wl scrotwmd
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-container

check-ns: libsession
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-ns ROOTFS=$(ROOTFS)

kernel:
	sh scripts/mkkernel.sh

vmm:
	cd vmm && $(MAKE) BUILDDIR=$(BUILDDIR)

check-kernel: libbus
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) $(BUILDDIR)/regress/vm_wire_test
	cd regress && sh test_kernel.sh

regress: swm-x11
	cd bin/swm-x11/regress && unset LD_PRELOAD && sh regress.sh

.PHONY: kernel vmm check-kernel all libswm libbus libsession swm-x11 swm-web swm-wl scrotwmd scrotwmctl clean test check-x11 check-wl check-e2e check-compositor-e2e check-x11-e2e check-container check-ns regress
