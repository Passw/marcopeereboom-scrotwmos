# libswm — platform-agnostic tiling library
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

include ../../mk/jobs.mk
CC ?= cc
AR ?= ar
CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -Wno-unused-parameter
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -g -fno-omit-frame-pointer
CFLAGS += -I../..
# asprintf(3) behind ALLOCSTR in swm_internal.h: glibc declares it only
# under _GNU_SOURCE (2.34 refuses without; 2.41 happens to allow).
CFLAGS += -D_GNU_SOURCE

# Absolute, as the top Makefile passes it: a dependency file (-MMD)
# names its target as make names it, run from here or from the top.
BUILDDIR ?= ../../build
override BUILDDIR := $(abspath $(BUILDDIR))
B = $(BUILDDIR)/lib/libswm

SRCS = swm.c win.c layout.c rules.c keybind.c focus.c workspace.c config.c conflex.c bar_fmt.c session_cfg.c safe_text.c color.c
OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))
LIB = $(B)/libswm.a

all: $(LIB)

$(LIB): $(OBJS)
	rm -f $@
	$(AR) rcs $@ $(OBJS)

DEPS = $(OBJS:.o=.d)

$(B)/%.o: %.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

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
	rm -f $(OBJS) $(DEPS) $(LIB)

.PHONY: all clean check-headers

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
