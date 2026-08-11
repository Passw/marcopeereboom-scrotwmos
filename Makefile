all: libswm backend-x11 backend-wayland backend-web

libswm:
	cd libswm && $(MAKE)

backend-x11: libswm
	cd backend-x11 && $(MAKE)

backend-web: libswm
	cd backend-web && $(MAKE)

backend-wayland: libswm
	cd backend-wayland && $(MAKE)

clean:
	cd libswm && $(MAKE) clean
	cd backend-x11 && $(MAKE) clean
	cd backend-web && $(MAKE) clean
	cd backend-wayland && $(MAKE) clean
	cd tests && $(MAKE) clean

test: libswm
	cd tests && $(MAKE) check

check-x11: all
	cd tests && $(MAKE) check-x11

check-wl: backend-wayland
	cd tests && $(MAKE) check-wl

regress: all
	cd backend-x11/tests && unset LD_PRELOAD && bash regress.sh

.PHONY: all libswm backend-x11 backend-web backend-wayland clean test check-x11 check-wl regress
