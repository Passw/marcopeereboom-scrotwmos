# scrotwmd — headless wlroots compositor (session daemon)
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
CFLAGS += -g -fno-omit-frame-pointer
CFLAGS += -D_GNU_SOURCE -DWLR_USE_UNSTABLE
CFLAGS += -I../.. -I$(B)
CFLAGS += $(shell pkg-config --cflags wlroots-0.20 xkbcommon wayland-server)

BUILDDIR ?= ../../build
B = $(BUILDDIR)/bin/scrotwmd
LDFLAGS += -L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
LDLIBS += -lbus -lcompat
LDLIBS += $(shell pkg-config --libs wlroots-0.20 xkbcommon wayland-server)

SCANNER = wayland-scanner

# wlroots' wlr_layer_shell_v1.h includes this generated header.
PROTO_HDR = $(B)/wlr-layer-shell-unstable-v1-protocol.h

PROG = $(B)/scrotwmd

all: $(PROG)

$(PROTO_HDR): ../swm-wl/wlr-layer-shell-unstable-v1.xml | $(B)
	$(SCANNER) server-header $< $@.tmp && mv $@.tmp $@

$(PROG): $(B)/main.o $(BUILDDIR)/lib/libbus/libbus.a | $(B)
	$(CC) $(LDFLAGS) -o $@ $(B)/main.o $(LDLIBS)

$(B)/main.o: main.c $(PROTO_HDR) | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ main.c

-include $(B)/main.d

$(B):
	mkdir -p $@

clean:
	rm -f $(B)/main.o $(B)/main.d $(PROTO_HDR) $(PROTO_HDR).tmp $(PROG)

.PHONY: all clean
