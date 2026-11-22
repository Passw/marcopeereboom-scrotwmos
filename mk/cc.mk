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
# warns of at link an error (lib/libcompat/banned.h), the header's sum
# in the command so an edit to it remakes every file it is forced into.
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
CFLAGS = $(TREE_LEVEL)
export TREE_LEVEL
STRICT = -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes \
	-Wmissing-prototypes -Wold-style-definition -Wformat=2 -Wundef \
	-Wwrite-strings -Wno-unused-parameter
TREE_FLAGS = -ffunction-sections -fdata-sections -fno-omit-frame-pointer \
	-I$(TOP)
BANNED_H = $(TOP)/lib/libcompat/banned.h
BANNED = -include $(BANNED_H) \
	-DBANNED_SUM=$(call once,BANNED_SUM,cksum < $(BANNED_H) | cut -d" " -f1)
TREE_CFLAGS = $(STRICT) $(TREE_FLAGS) $(BANNED)
TREE_BASE = $(TREE_LEVEL) $(TREE_FLAGS)
BUILDDIR ?= $(TOP)/build
override BUILDDIR := $(abspath $(BUILDDIR))
HOST_PC_PATH := $(shell pkg-config --variable=pc_path pkg-config 2>/dev/null)
dom0_pkg = PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR=$(1)/wlr-pixman/prefix/lib/pkgconfig:$(1)/prefix/lib/pkgconfig:$(1)/prefix/share/pkgconfig:$(HOST_PC_PATH) pkg-config
PKG_CONFIG = $(if $(DOM0),$(call dom0_pkg,$(DOM0)),pkg-config)
include $(TOP)/mk/jobs.mk

# A target made again only when the command that makes it changed or a
# prerequisite's bytes did: its rule names FORCE among its prerequisites,
# its recipe is $(call if_changed,NAME) with the command in cmd_NAME, and
# the command that made it is kept beside it in $@.cmd, the digests of
# its prerequisites in $@.sum.  An edit to a Makefile remakes nothing
# unless it changes a target's command; a flag changed remakes exactly
# the targets it is passed to.  A prerequisite newer with the same bytes
# (a source touched, or made again as it was) remakes nothing: the
# target is left as it was, with its time, so nothing after it is made
# again; the next make reads the digests again, a few files'.  When
# neither changed the recipe is empty: no shell runs, and the target,
# untouched, remakes nothing after it.  FORCE is never the default goal; a goal set
# before this file (mk/agent.mk's) stays.
.PHONY: FORCE
FORCE:
.DEFAULT_GOAL := $(filter-out FORCE,$(.DEFAULT_GOAL))
# A variable that is a command's output (pkg-config's), run the first time
# it is used and kept: VAR = $(call once,VAR,command).  Not at each
# command's expansion, and not in a make that never uses it.
once = $(eval $(1) := $$(shell $(2)))$($(1))
# The two commands compared whole, as strings: an argument moved or said
# twice is a change.
cmd_kept = $(strip $(file <$@.cmd))
cmd_now = $(strip $(cmd_$(1)))
cmd_changed = $(subst $(cmd_kept),,$(call cmd_now,$(1)))$(subst \
	$(call cmd_now,$(1)),,$(cmd_kept))
cmd_quote = '$(subst ','\'',$(1))'
# The prerequisites' digests, by path: none read no input.
if_sums = $(if $(filter-out FORCE,$^),sha256sum $(filter-out FORCE,$^),:)
if_run = printf '%s\n' $(call cmd_quote,$(cmd_$(1))); \
	{ $(cmd_$(1)); } && printf '%s\n' $(call cmd_quote,$(cmd_$(1))) > $@.cmd \
	&& { $(if_sums); } > $@.sum
# The files the digests were taken of, each its bytes still, and each
# prerequisite newer one of them: one not, as a header the last make did
# not know of, makes the target again.
if_same = [ -f $@ ] && sha256sum -c --status $@.sum 2>/dev/null && \
	( for f in $(filter-out FORCE,$?); do awk -v f="$$f" \
	'$$2 == f { k = 1 } END { exit !k }' $@.sum || exit 1; done )
if_changed = $(if $(strip $(call cmd_changed,$(1))),@$(call if_run,$(1)),$(if \
	$(strip $(filter-out FORCE,$?)),@if $(if_same); then :; else \
	$(call if_run,$(1)); fi))
