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
# mk/bsd.prog.mk -- a program, as OpenBSD's bsd.prog.mk: PROG linked
# from its objects (mk/bsd.own.mk), and linked again when one, or an
# archive it links, changes.
#
#	PROG	the program's name
#	LDADD	what it links: -l and -L, or archives by path
#	DPADD	the archives it links, whose change links it again
#	PROG_FILE	where it is made: $(B)/$(PROG), unless named
#

include $(dir $(lastword $(MAKEFILE_LIST)))bsd.own.mk

PROG_FILE ?= $(B)/$(PROG)
CLEANFILES += $(PROG_FILE) $(PROG_FILE).cmd
all: $(PROG_FILE)

cmd_ld = $(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDADD)
$(PROG_FILE): $(OBJS) $(DPADD) $(MKDEPS) | $(B)
	$(cmd_ld)
	@$(call keep_cmd,$(cmd_ld))

# The end of a static link's command: its messages kept in $@.link, and
# the link failed, shown, when it warns (a static libc's stubs say so).
ld_quiet = 2> $@.link || { cat $@.link >&2; exit 1; }; \
	! grep -qi warning $@.link || { cat $@.link >&2; \
	echo "$(@F): the static link warns" >&2; exit 1; }
