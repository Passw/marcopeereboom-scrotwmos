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
# mk/bsd.lib.mk -- a library, as OpenBSD's bsd.lib.mk: the archive
# lib$(LIB).a of its objects (mk/bsd.own.mk), made afresh when one
# changes, as ar only adds and replaces: an object no longer in OBJS
# would stay in it and still be linked.
#
#	LIB	the library's name: libLIB.a
#

include $(dir $(lastword $(MAKEFILE_LIST)))bsd.own.mk

LIB_A = $(B)/lib$(LIB).a
CLEANFILES += $(LIB_A)
all: $(LIB_A)

cmd_ar = rm -f $@ && $(AR) rcs $@ $(OBJS)
$(LIB_A): $(OBJS) FORCE
	$(call if_changed,ar)
