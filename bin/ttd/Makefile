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

# ttd -- byol's time travel, libtt's second host (doc/design-byol-timetravel.md)

include ../../mk/cc.mk
CFLAGS += $(TREE_CFLAGS) -D_GNU_SOURCE

B = $(BUILDDIR)/bin/ttd
LIBS = $(BUILDDIR)/lib/libsession/libsession.a \
    $(BUILDDIR)/lib/libkeys/libkeys.a $(BUILDDIR)/lib/libcompat/libcompat.a
LDFLAGS += -Wl,--gc-sections

PROG = $(B)/ttd

all: $(PROG)

cmd_ld = $(CC) $(LDFLAGS) -o $@ $(B)/main.o $(LIBS)
$(PROG): $(B)/main.o $(LIBS) FORCE | $(B)
	$(call if_changed,ld)

cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ main.c
$(B)/main.o: main.c FORCE | $(B)
	$(call if_changed,cc)

-include $(B)/main.d

$(B):
	mkdir -p $@

clean:
	rm -f $(B)/main.o $(B)/main.d $(PROG) $(B)/main.o.cmd $(PROG).cmd

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
