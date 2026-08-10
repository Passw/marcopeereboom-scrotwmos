all: libswm backend-x11

libswm:
	cd libswm && $(MAKE)

backend-x11: libswm
	cd backend-x11 && $(MAKE)

backend-web: libswm
	cd backend-web && $(MAKE)

clean:
	cd libswm && $(MAKE) clean
	cd backend-x11 && $(MAKE) clean
	cd backend-web && $(MAKE) clean
	cd tests && $(MAKE) clean

test: libswm
	cd tests && $(MAKE) check

regress: all
	cd backend-x11/tests && unset LD_PRELOAD && bash regress.sh

.PHONY: all libswm backend-x11 backend-web clean test regress
