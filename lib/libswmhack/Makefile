# libswmhack — spectrwm's preload library, for swm-x11 (VENDOR)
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

include ../../mk/cc.mk
# Vendored verbatim (VENDOR): -w and the tree's base, as mk/cc.mk says.
CFLAGS = -w $(TREE_BASE) -std=c99 -D_GNU_SOURCE -fPIC
X_CFLAGS = $(call once,X_CFLAGS,pkg-config --cflags x11 xt xcb)
CFLAGS += $(X_CFLAGS)

B = $(BUILDDIR)/lib/libswmhack
LIB = $(B)/libswmhack.so

all: $(LIB)

cmd_ld = $(CC) $(CFLAGS) -shared -Wl,-soname,libswmhack.so -o $@ \
	swm_hack.c -ldl
$(LIB): swm_hack.c VENDOR FORCE | $(B)
	$(call if_changed,ld)

$(B):
	mkdir -p $@

clean:
	rm -f $(LIB) $(LIB).cmd

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
