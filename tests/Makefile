# Tests for scrotwmos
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

CC ?= cc
CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -Wno-unused-parameter
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -I..
LDFLAGS += -Wl,--gc-sections

WL_CFLAGS = $(shell pkg-config --cflags wayland-client 2>/dev/null)
WL_LIBS = $(shell pkg-config --libs wayland-client 2>/dev/null)

LIBSWM = ../libswm/libswm.a
LIBBUS = ../bus/libbus.a
LIBSESSION = ../session/libsession.a

TESTS = test_libswm
BUS_TESTS = test_bus_msg test_bus_conn
SESSION_TESTS = test_session

all: $(TESTS) $(BUS_TESTS) $(SESSION_TESTS)

test_libswm: test_libswm.c stubs.c $(LIBSWM)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_libswm.c stubs.c $(LIBSWM)

test_bus_msg: test_bus_msg.c $(LIBBUS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_bus_msg.c -L../bus -lbus

test_bus_conn: test_bus_conn.c $(LIBBUS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_bus_conn.c -L../bus -lbus

test_session: test_session.c $(LIBSESSION)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_session.c -L../session -lsession

# Wayland test client — requires wayland-client and wayland-scanner.
xdg-shell-protocol.h: /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
	wayland-scanner client-header $< $@

xdg-shell-protocol.c: /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
	wayland-scanner private-code $< $@

wl_test_client: wl_test_client.c xdg-shell-protocol.h xdg-shell-protocol.c
	$(CC) -Wall -Wextra -Werror $(WL_CFLAGS) -o $@ wl_test_client.c xdg-shell-protocol.c $(WL_LIBS)

check: $(TESTS) $(BUS_TESTS) $(SESSION_TESTS)
	@echo "=== Running libswm unit tests ==="
	@./test_libswm
	@echo ""
	@echo "=== Running bus_msg unit tests ==="
	@./test_bus_msg
	@echo ""
	@echo "=== Running bus_conn integration tests ==="
	@./test_bus_conn
	@echo ""
	@echo "=== Running session unit tests ==="
	@./test_session
	@echo ""

# Integration tests require Xvfb + built swm-x11.
check-x11: $(TESTS)
	@echo "=== Running libswm unit tests ==="
	@./test_libswm
	@echo ""
	@echo "=== Running X11 integration tests ==="
	@sh test_x11_integration.sh ../backend-x11/swm-x11
	@echo ""

# Wayland integration tests — headless, no GPU required.
check-wl: wl_test_client
	@echo "=== Running Wayland integration tests ==="
	@sh test_wl_integration.sh ../backend-wayland/swm-wl
	@echo ""

clean:
	rm -f $(TESTS) $(BUS_TESTS) $(SESSION_TESTS) wl_test_client xdg-shell-protocol.h xdg-shell-protocol.c

.PHONY: all check check-x11 check-wl clean
