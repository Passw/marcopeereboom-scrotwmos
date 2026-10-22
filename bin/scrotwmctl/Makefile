# scrotwmctl — test client for bus protocol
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

include ../../mk/jobs.mk
CC ?= cc
CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -Wno-unused-parameter
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -g -fno-omit-frame-pointer
CFLAGS += -I../..

# Absolute, as the top Makefile passes it: a dependency file (-MMD)
# names its target as make names it, run from here or from the top.
BUILDDIR ?= ../../build
override BUILDDIR := $(abspath $(BUILDDIR))
B = $(BUILDDIR)/bin/scrotwmctl
LDFLAGS += -L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
LDLIBS += -lbus -lcompat

PROG = $(B)/scrotwmctl

all: $(PROG)

$(PROG): $(B)/main.o $(BUILDDIR)/lib/libbus/libbus.a | $(B)
	$(CC) $(LDFLAGS) -o $@ $(B)/main.o $(LDLIBS)

$(B)/main.o: main.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ main.c

-include $(B)/main.d

$(B):
	mkdir -p $@

clean:
	rm -f $(B)/main.o $(B)/main.d $(PROG)

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
