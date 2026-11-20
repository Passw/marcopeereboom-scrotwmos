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

# libtt -- time travel (doc/design-libtt.md, doc/design-byol-timetravel.md
# "The tools"): its points and places (tt.c), the place's own half
# (agent.c, serve.c, place.c), which ttvm's swm-tt links alone, byol's
# host of it (byol.c), ttd's and tt's, and tt's place child (child.c).

include ../../mk/cc.mk
AR ?= ar
CFLAGS += $(TREE_CFLAGS)

B = $(BUILDDIR)/lib/libtt
SRCS = tt.c agent.c serve.c place.c byol.c child.c restore.c
OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))
# The place half: GNU's calls, and serve.c's beat thread.
$(addprefix $(B)/, agent.o serve.o place.o child.o): CFLAGS += \
    -D_GNU_SOURCE -pthread
$(B)/byol.o $(B)/restore.o: CFLAGS += -D_GNU_SOURCE
DEPS = $(OBJS:.o=.d)
LIB = $(B)/libtt.a

all: $(LIB)

cmd_ar = rm -f $@ && $(AR) rcs $@ $(OBJS)
$(LIB): $(OBJS) FORCE
	$(call if_changed,ar)

cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
$(B)/%.o: %.c FORCE | $(B)
	$(call if_changed,cc)

-include $(DEPS)

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(DEPS) $(LIB) $(OBJS:=.cmd) $(LIB).cmd

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
