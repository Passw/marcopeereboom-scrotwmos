#
# Copyright (c) 2009-2026 Marco Peereboom <marco@peereboom.us>
# Copyright (c) 2009-2011 Ryan McBride <mcbride@countersiege.com>
# Copyright (c) 2009 Darrin Chandler <dwchandler@stilyagin.com>
# Copyright (c) 2009 Pierre-Yves Ritschard <pyr@spootnik.org>
# Copyright (c) 2010 Tuukka Kataja <stuge@xor.fi>
# Copyright (c) 2011 Jason L. Wright <jason@thought.net>
# Copyright (c) 2011-2026 Reginald Kennedy <rk@rejii.com>
# Copyright (c) 2011-2012 Lawrence Teo <lteo@lteo.net>
# Copyright (c) 2011-2012 Tiago Cunha <tcunha@gmx.com>
# Copyright (c) 2012-2015 David Hill <dhill@mindcry.org>
# Copyright (c) 2014-2015 Yuri D'Elia <yuri.delia@eurac.edu>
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

# libswm — platform-agnostic tiling library

include ../../mk/cc.mk
AR ?= ar
CFLAGS += $(TREE_CFLAGS)
# asprintf(3) behind ALLOCSTR in swm_internal.h: glibc declares it only
# under _GNU_SOURCE (2.34 refuses without; 2.41 happens to allow).
CFLAGS += -D_GNU_SOURCE
# keysym.c: the key names are xkbcommon's -- the dom0's, in its build.
XKB_CFLAGS = $(call once,XKB_CFLAGS,$(PKG_CONFIG) --cflags xkbcommon)
CFLAGS += $(XKB_CFLAGS)

B = $(BUILDDIR)/lib/libswm

SRCS = swm.c win.c layout.c rules.c keybind.c focus.c workspace.c config.c conflex.c bar_fmt.c session_cfg.c safe_text.c color.c keysym.c bar_script.c
OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))
LIB = $(B)/libswm.a

all: $(LIB)

cmd_ar = rm -f $@ && $(AR) rcs $@ $(OBJS)
$(LIB): $(OBJS) FORCE
	$(call if_changed,ar)

DEPS = $(OBJS:.o=.d)

cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
$(B)/%.o: %.c FORCE | $(B)
	$(call if_changed,cc)

-include $(DEPS)

$(B):
	mkdir -p $@

check-headers:
	@echo "Checking swm.h compiles standalone..."
	@echo '#include "lib/libswm/swm.h"' | $(CC) $(CFLAGS) -fsyntax-only -xc -
	@echo "Checking swm_internal.h compiles standalone..."
	@echo '#include "lib/libswm/swm_internal.h"' | $(CC) $(CFLAGS) -fsyntax-only -xc -
	@echo "Headers OK."

clean:
	rm -f $(OBJS) $(DEPS) $(LIB) $(OBJS:=.cmd) $(LIB).cmd

.PHONY: all clean check-headers

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
