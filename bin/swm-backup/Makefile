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

# swm-backup -- the backup VM's /init (doc/design-timemachine-place.md,
# "The backup VM"); static, for its initramfs

include ../../mk/cc.mk

B = $(BUILDDIR)/bin/swm-backup

CFLAGS += $(TREE_CFLAGS)
CFLAGS += -D_GNU_SOURCE -pthread
CFLAGS += -MMD -MP
LDFLAGS += -static -pthread -Wl,--gc-sections

# The bus's port, the agent's scan (lib/libbus/bus_port.c), the one
# beneath rule (lib/libsession) and the whole read and write
# (lib/libcompat).
vpath bus_port.c ../../lib/libbus
vpath beneath.c ../../lib/libsession
vpath rw.c ../../lib/libcompat
SRCS = main.c bus_port.c beneath.c rw.c
OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))
# The place's own half of libtt (agent.c, serve.c, place.c): an archive,
# so only what main.c reaches links.
LIBS = $(BUILDDIR)/lib/libtt/libtt.a

PROG = $(B)/swm-backup

all: $(PROG)

$(B):
	mkdir -p $(B)

cmd_cc = $(CC) $(CFLAGS) -c -o $@ $<
$(B)/%.o: %.c FORCE | $(B)
	$(call if_changed,cc)

cmd_ld = $(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)
$(PROG): $(OBJS) $(LIBS) FORCE
	$(call if_changed,ld)

-include $(wildcard $(B)/*.d)

clean:
	rm -rf $(B)

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
