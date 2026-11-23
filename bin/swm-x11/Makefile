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
# The build's version, from the VERSION_FILE the top make gives
# (mk/version.mk): VERSION on a release, else VERSION+g<commit>.
ifneq ($(MAKECMDGOALS),clean)
ifeq ($(VERSION_FILE),)
$(error no VERSION_FILE: make swm-x11 from the tree's top)
endif
BUILDVERSION :=	$(word 1,$(file <$(VERSION_FILE)))
ifeq ("$(BUILDVERSION)", "")
$(error no version in $(VERSION_FILE): make swm-x11 from the tree's top)
endif
endif
# The release, as F9 says it: release/VERSION, the one place it is set.
SWM_VERSION :=	$(shell cat ../../release/VERSION)
CFLAGS +=	$(TREE_CFLAGS)
CFLAGS +=	-DHAVE_XCB_UTIL -DHAVE_XFT
# The version where it is said (main.c, x11_action.c), the commit and the
# preload spawn() puts in a program's LD_PRELOAD (lib/libswmhack) in
# main.c, on those objects alone: a new commit or a moved tree compiles
# them and nothing else (value_file, mk/cc.mk).
VERSION_FLAGS =	-DSWM_VERSION=\"$(SWM_VERSION)\"
MAIN_FLAGS =	$(VERSION_FLAGS) -DSWM_BUILDSTR=\"$(BUILDVERSION)\" \
		-DSWM_LIB=\"$(abspath $(BUILDDIR))/lib/libswmhack/libswmhack.so\"
# asprintf(3) behind ALLOCSTR from swm_internal.h; see lib/libswm/Makefile.
CFLAGS +=	-D_GNU_SOURCE
PC_CFLAGS =	$(call once,PC_CFLAGS,pkg-config --cflags xcb xcb-icccm xcb-randr xcb-keysyms \
		    xcb-event xcb-xtest x11 x11-xcb xcursor xft fontconfig)
CFLAGS +=	$(PC_CFLAGS)

LDFLAGS +=	-L$(BUILDDIR)/lib/libswm -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
LDADD +=	-lswm -lcompat
PC_LIBS =	$(call once,PC_LIBS,pkg-config --libs xkbcommon xcb xcb-icccm xcb-randr xcb-keysyms \
		    xcb-event xcb-xtest x11 x11-xcb xcursor xft fontconfig)
LDADD +=	$(PC_LIBS)

PROG =		swm-x11

SRCS =		main.c \
		x11_action.c \
		x11_bar.c \
		x11_conf.c \
		x11_ewmh.c \
		x11_hid.c \
		x11_manage.c \
		x11_randr.c \
		x11_stacking.c

DPADD =		$(BUILDDIR)/lib/libswm/libswm.a \
		$(BUILDDIR)/lib/libcompat/libcompat.a
include ../../mk/bsd.prog.mk

$(B)/main.o: CFLAGS += $(MAIN_FLAGS)
$(B)/x11_action.o: CFLAGS += $(VERSION_FLAGS)
$(B)/main.o: $(call value_file,$(B)/.main-flags,MAIN_FLAGS)
$(B)/x11_action.o: $(call value_file,$(B)/.version,VERSION_FLAGS)

