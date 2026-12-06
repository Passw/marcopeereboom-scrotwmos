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
# mk/cc.mk -- the tree's C build, said once, for every Makefile that
# compiles a file of ours.  CFLAGS is the level, -O2 -g unless the
# environment says; TREE_LEVEL carries it to a sub-make apart from what
# the parent's Makefile appended to CFLAGS, since an environment variable
# is passed on with its appended value.  A file of ours is STRICT and
# TREE_FLAGS, together TREE_CFLAGS, with BANNED: a call OpenBSD's libc
# warns of at link an error (lib/libcompat/banned.h), which -MMD names among
# the headers of every file it is forced into.
# A vendored file is -w and TREE_BASE, the level and TREE_FLAGS.
# BUILDDIR is absolute: a dependency file (-MMD) names its target as
# make names it, from the directory or from the top.  PKG_CONFIG is the
# pkg-config a build asks about a library: the host's, or with DOM0 set
# (the top Makefile's musl build passes it) the dom0's, which answers
# from that dom0's prefixes first, its wlroots, then the prefix, and from
# the host's paths only for what no prefix has.  TOP is the tree's root
# from the including Makefile's directory.
#
TOP := $(patsubst %/mk/cc.mk,%,$(lastword $(MAKEFILE_LIST)))
CC ?= cc
ifeq ($(origin CFLAGS),command line)
$(error CFLAGS: set it in the environment, not on the command line)
endif
ifndef TREE_LEVEL
TREE_LEVEL := $(or $(CFLAGS),-O2 -g)
endif
# A test switch (-DSWM_TEST_KEYS, a census) is a goal's own, never the
# environment's: CFLAGS or TREE_LEVEL reaches every build, the release's
# and the dom0's too, past each switch's #error.
TREE_LEVEL_TEST := $(strip $(foreach w,$(TREE_LEVEL),$(if \
    $(findstring TEST,$(w))$(findstring CENSUS,$(w)),$(w))))
ifneq ($(TREE_LEVEL_TEST),)
$(error CFLAGS or TREE_LEVEL holds a test switch, $(TREE_LEVEL_TEST): \
    a test build is a goal's own)
endif
CFLAGS = $(TREE_LEVEL)
export TREE_LEVEL
STRICT = -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes \
	-Wmissing-prototypes -Wold-style-definition -Wformat=2 -Wundef \
	-Wwrite-strings -Wno-unused-parameter
TREE_FLAGS = -ffunction-sections -fdata-sections -fno-omit-frame-pointer \
	-I$(TOP)
BANNED_H = $(TOP)/lib/libcompat/banned.h
BANNED = -include $(BANNED_H)
TREE_CFLAGS = $(STRICT) $(TREE_FLAGS) $(BANNED)
TREE_BASE = $(TREE_LEVEL) $(TREE_FLAGS)
BUILDDIR ?= $(TOP)/build
override BUILDDIR := $(abspath $(BUILDDIR))
HOST_PC_PATH := $(shell pkg-config --variable=pc_path pkg-config 2>/dev/null)
dom0_pkg = PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR=$(1)/wlr-pixman/prefix/lib/pkgconfig:$(1)/prefix/lib/pkgconfig:$(1)/prefix/share/pkgconfig:$(HOST_PC_PATH) pkg-config
PKG_CONFIG = $(if $(DOM0),$(call dom0_pkg,$(DOM0)),pkg-config)
include $(TOP)/mk/jobs.mk

# A target is made again when a prerequisite is newer, as make does.  A
# compile or a link also names MKDEPS: the Makefile that sets its flags,
# this file, and the compiler and level (CC_LEVEL), so a flag changed
# makes it again.  FORCE is a prerequisite that is never a file, for a
# rule that must run at every make; it is never the default goal, and a
# goal set before this file (mk/agent.mk's) stays.
MKDEPS = $(firstword $(MAKEFILE_LIST)) $(TOP)/mk/cc.mk \
	$(call value_file,$(or $(B),$(BUILDDIR))/.cc,CC_LEVEL)
CC_LEVEL = $(CC) $(TREE_LEVEL)
# A value a build takes from a variable, not a file (a flag on the
# command line, the commit): $(call value_file,FILE,VAR) is FILE, a target
# of its own, written when a goal needs it and it does not hold VAR's
# value, so a target that names it is made again when the value changes,
# and only then.  A make that needs no FILE does not write it: a make of
# other flags leaves it as the last make that needed it.  Its recipe is a
# make function, no shell; make -n writes it too.  The rule is made once
# for each FILE, and is never the default goal.
value_eq = $(and $(findstring x$(1)x,x$(2)x),$(findstring x$(2)x,x$(1)x))
define value_rule
$(1): FORCE
	@$$(if $$(and $$(wildcard $$@),$$(call value_eq,$$(file <$$@),$$($(2)))),,$$(shell mkdir -p $$(@D))$$(file >$$@,$$($(2))))
endef
value_file = $(if $(value_of_$(1)),,$(eval value_of_$(1) := $(2))$(eval \
	value_dg := $$(.DEFAULT_GOAL))$(eval $(call value_rule,$(1),$(2)))$(eval \
	.DEFAULT_GOAL := $$(value_dg)))$(1)
.PHONY: FORCE
FORCE:
.DEFAULT_GOAL := $(filter-out FORCE,$(.DEFAULT_GOAL))
# The command that made $@, kept beside it in $@.cmd for what asks how a
# binary was built (regress/ta_deps.sh): $(call keep_cmd,$(cmd_ld)).
keep_cmd = printf '%s\n' '$(subst ','\'',$(1))' > $@.cmd
# A variable that is a command's output (pkg-config's), run the first time
# it is used and kept: VAR = $(call once,VAR,command).  Not at each
# command's expansion, and not in a make that never uses it.
once = $(eval $(1) := $$(shell $(2)))$($(1))
