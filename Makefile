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

check-x11: all
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-x11

check-wl: swm-wl
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-wl

check-e2e: libbus scrotwmd
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-e2e

check-compositor-e2e: all
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-compositor-e2e

check-full-e2e: swm-wl
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-full-e2e

check-keybindings-e2e: swm-wl
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-keybindings-e2e

check-apps-e2e: swm-wl
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-apps-e2e

check-config-e2e: swm-wl
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-config-e2e

check-all-e2e: swm-wl
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) check-all-e2e

regress: all
	cd bin/swm-x11/regress && unset LD_PRELOAD && bash regress.sh

.PHONY: all libswm libbus libsession swm-x11 swm-web swm-wl scrotwmd scrotwmctl clean test check-x11 check-wl check-e2e check-compositor-e2e check-full-e2e check-keybindings-e2e check-apps-e2e check-config-e2e check-all-e2e regress
