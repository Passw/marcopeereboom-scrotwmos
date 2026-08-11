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
CFLAGS += -I../libswm

LIBSWM = ../libswm/libswm.a

TESTS = test_libswm

all: $(TESTS)

test_libswm: test_libswm.c stubs.c $(LIBSWM)
	$(CC) $(CFLAGS) -o $@ test_libswm.c stubs.c $(LIBSWM)

check: $(TESTS)
	@echo "=== Running libswm unit tests ==="
	@./test_libswm
	@echo ""

# Integration tests require Xvfb + built swm-x11.
check-x11: $(TESTS)
	@echo "=== Running libswm unit tests ==="
	@./test_libswm
	@echo ""
	@echo "=== Running X11 integration tests ==="
	@sh test_x11_integration.sh ../backend-x11/swm-x11
	@echo ""

clean:
	rm -f $(TESTS)

.PHONY: all check check-x11 clean
