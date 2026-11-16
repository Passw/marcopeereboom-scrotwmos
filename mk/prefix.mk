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

#
# mk/prefix.mk -- the libraries of the static stack whose stamp says
# built while what their build installed is no longer in the prefix.
#
# mk/agent.mk builds each library of bin/swm-wl/upstream into
# <out>/prefix, and writes <out>/<name>.stamp last.  With the stamp it
# writes <out>/<name>.files: each file the build installed, by its path
# under the prefix, none with a space, a glob character or a % in it.  A
# stamp stands for its library only while every one of those files is
# there: a prefix emptied or cut short under its stamps must build
# again, not be linked against.  A stamp with no list is a build from
# before the lists, and is held for one whose files are gone.
#
# $(call prefix_gone,<out>,<names>) is each name whose stamp is in out
# and whose files are not all in out/prefix, and says on stderr what is
# missing.  A name with no stamp is not built, and is left to make.
# mk/agent.mk asks it in the build root; the top Makefile from the
# host, on the root's out.
#
#     make -f mk/prefix.mk prefix-gone OUT=<out> NAMES='<name> ...'
#
# prints them, for regress/test_build.sh.
#

prefix_gone = $(strip $(foreach n,$(2),$(if $(wildcard $(1)/$(n).stamp), \
	$(call prefix_gone_list,$(1),$(n),$(file <$(1)/$(n).files)))))
# <out>, <name>, its list: the name, said, when the list is empty or a
# file on it is gone.
prefix_gone_list = $(if $(strip $(3)),$(call prefix_gone_files,$(2), \
	$(filter-out $(wildcard $(addprefix $(1)/prefix/,$(3))), \
	$(addprefix $(1)/prefix/,$(3))),$(1)),$(call prefix_say,$(2): \
	built but with no list of what it installed: built again)$(2))
prefix_gone_files = $(if $(strip $(2)),$(call prefix_say,$(1): \
	$(words $(2)) of the files it installed are gone from the prefix \
	($(patsubst $(3)/prefix/%,%,$(firstword $(2))) first): built \
	again)$(1))
prefix_say = $(warning agent: $(1))

.PHONY: prefix-gone
prefix-gone:
	@printf '%s\n' $(call prefix_gone,$(OUT),$(NAMES))
