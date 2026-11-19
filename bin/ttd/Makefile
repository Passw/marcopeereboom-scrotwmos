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
CFLAGS += $(TREE_CFLAGS) -D_GNU_SOURCE -pthread -MMD -MP

B = $(BUILDDIR)/bin/ttd
LIBS = $(BUILDDIR)/lib/libsession/libsession.a \
    $(BUILDDIR)/lib/libkeys/libkeys.a $(BUILDDIR)/lib/libcompat/libcompat.a
LDFLAGS += -pthread -Wl,--gc-sections

# ttd, and ttd-place: the place agent a dom0 runs in its backup VM,
# exec'd here by ttd (agent_host.c), bin/swm-backup's command loop,
# place work and mount.
vpath agent.c ../swm-backup
vpath serve.c ../swm-backup
vpath place.c ../swm-backup
TTD_OBJS = $(B)/main.o
PLACE_OBJS = $(addprefix $(B)/, agent_host.o agent.o serve.o place.o)

PROG = $(B)/ttd
PLACE = $(B)/ttd-place

all: $(PROG) $(PLACE)

$(PROG): private cmd_ld = $(CC) $(LDFLAGS) -o $@ $(TTD_OBJS) $(LIBS)
$(PROG): $(TTD_OBJS) $(LIBS) FORCE | $(B)
	$(call if_changed,ld)

$(PLACE): private cmd_ld = $(CC) $(LDFLAGS) -o $@ $(PLACE_OBJS) $(LIBS)
$(PLACE): $(PLACE_OBJS) $(LIBS) FORCE | $(B)
	$(call if_changed,ld)

cmd_cc = $(CC) $(CFLAGS) -c -o $@ $<
$(B)/%.o: %.c FORCE | $(B)
	$(call if_changed,cc)

-include $(wildcard $(B)/*.d)

$(B):
	mkdir -p $@

clean:
	rm -rf $(B)

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
