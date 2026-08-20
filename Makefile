BUILDDIR := $(CURDIR)/build

all: libswm bus session backend-x11 backend-wayland backend-web scrotwmd scrotwmctl

libswm:
	cd libswm && $(MAKE) BUILDDIR=$(BUILDDIR)

bus:
	cd bus && $(MAKE) BUILDDIR=$(BUILDDIR)

session:
	cd session && $(MAKE) BUILDDIR=$(BUILDDIR)

backend-x11: libswm
	cd backend-x11 && $(MAKE) BUILDDIR=$(BUILDDIR)

backend-web: libswm
	cd backend-web && $(MAKE) BUILDDIR=$(BUILDDIR)

backend-wayland: libswm
	cd backend-wayland && $(MAKE) BUILDDIR=$(BUILDDIR)

scrotwmd: bus
	cd scrotwmd && $(MAKE) BUILDDIR=$(BUILDDIR)

scrotwmctl: bus
	cd scrotwmctl && $(MAKE) BUILDDIR=$(BUILDDIR)

clean:
	rm -rf $(BUILDDIR)

test: libswm bus session
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check

check-x11: all
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check-x11

check-wl: backend-wayland
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check-wl

check-e2e: bus scrotwmd
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check-e2e

check-compositor-e2e: all
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check-compositor-e2e

check-full-e2e: backend-wayland
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check-full-e2e

check-keybindings-e2e: backend-wayland
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check-keybindings-e2e

check-apps-e2e: backend-wayland
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check-apps-e2e

check-config-e2e: backend-wayland
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check-config-e2e

check-all-e2e: backend-wayland
	cd tests && $(MAKE) BUILDDIR=$(BUILDDIR) check-all-e2e

regress: all
	cd backend-x11/tests && unset LD_PRELOAD && bash regress.sh

.PHONY: all libswm bus session backend-x11 backend-web backend-wayland scrotwmd scrotwmctl clean test check-x11 check-wl check-e2e check-compositor-e2e check-full-e2e check-keybindings-e2e check-apps-e2e check-config-e2e check-all-e2e regress
