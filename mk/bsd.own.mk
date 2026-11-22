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
# mk/bsd.own.mk -- what every library and program Makefile shares, as
# OpenBSD's bsd.own.mk and sys.mk are: the tree's flags (mk/cc.mk), the
# objects of SRCS in the build's own directory for this one, B, each
# compiled when its command or an input changes (if_changed), the
# headers each read (-MMD), clean, and no target left by a failure.
# bsd.lib.mk and bsd.prog.mk include it.  A Makefile includes mk/cc.mk
# first, as OpenBSD's make reads sys.mk first, then sets what it builds,
# includes bsd.lib.mk or bsd.prog.mk, and adds what is its own below.
#
#	SRCS	the C sources, here or in another directory (found by
#		vpath); an object is named by its file
#	OBJS	objects of rules of the Makefile's own, after SRCS's
#	CLEANFILES	more for clean to remove
#	CLEANDIRS	directories for clean to remove whole
#

# all, first: the goal of a make given none.
all:

$(if $(TOP),,$(error mk/bsd.own.mk: include mk/cc.mk first))
AR ?= ar
B ?= $(BUILDDIR)/$(patsubst $(abspath $(TOP))/%,%,$(CURDIR))

OBJS := $(addprefix $(B)/,$(notdir $(SRCS:.c=.o))) $(OBJS)
vpath %.c $(sort $(filter-out ./,$(dir $(SRCS))))

cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
$(B)/%.o: %.c FORCE | $(B)
	$(call if_changed,cc)

$(B):
	mkdir -p $@

-include $(wildcard $(B)/*.d)

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(OBJS:=.cmd) $(CLEANFILES) \
	    $(addsuffix .cmd,$(CLEANFILES))
	$(if $(CLEANDIRS),rm -rf $(CLEANDIRS))

.PHONY: all clean
# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
