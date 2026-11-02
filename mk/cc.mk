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
# TREE_FLAGS, together TREE_CFLAGS; a vendored file is -w and TREE_BASE,
# the level and TREE_FLAGS.  BUILDDIR is absolute: a dependency file
# (-MMD) names its target as make names it, from the directory or from
# the top.  MK is what an object is remade after.  PKG_CONFIG is the
# pkg-config a build asks about a library: the host's, or with DOM0 set
# (the top Makefile's musl build passes it) the dom0's, which answers
# from that dom0's prefixes first, its wlroots, then the prefix, and from
# the host's paths only for what no prefix has.  TOP is the tree's root
# from the including Makefile's directory.
#
TOP := $(patsubst %/mk/cc.mk,%,$(lastword $(MAKEFILE_LIST)))
MK = Makefile $(TOP)/mk/cc.mk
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
TREE_CFLAGS = $(STRICT) $(TREE_FLAGS)
TREE_BASE = $(TREE_LEVEL) $(TREE_FLAGS)
BUILDDIR ?= $(TOP)/build
override BUILDDIR := $(abspath $(BUILDDIR))
HOST_PC_PATH := $(shell pkg-config --variable=pc_path pkg-config 2>/dev/null)
dom0_pkg = PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR=$(1)/wlr-pixman/prefix/lib/pkgconfig:$(1)/prefix/lib/pkgconfig:$(1)/prefix/share/pkgconfig:$(HOST_PC_PATH) pkg-config
PKG_CONFIG = $(if $(DOM0),$(call dom0_pkg,$(DOM0)),pkg-config)
include $(TOP)/mk/jobs.mk
