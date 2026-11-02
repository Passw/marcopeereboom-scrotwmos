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
# compiles a file of ours: the compiler; STRICT, the warning set that
# file is held to (a vendored file is built with -w instead, where its
# Makefile says so); TREE_BASE, -O2 with the sections a final link's
# gc drops, the debug info, and the tree's root as the include root,
# what a vendored file is built with beside its -w; TREE_CFLAGS, STRICT
# and TREE_BASE; BUILDDIR, absolute as the top Makefile passes it, since a
# dependency file (-MMD) names its target as make names it, run from
# the directory or from the top; and MK, what an object is to be made
# again after: its Makefile, and this.  TOP is the tree's root from
# the including Makefile's directory.
#
TOP := $(patsubst %/mk/cc.mk,%,$(lastword $(MAKEFILE_LIST)))
MK = Makefile $(TOP)/mk/cc.mk
CC ?= cc
STRICT = -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes \
	-Wmissing-prototypes -Wold-style-definition -Wformat=2 -Wundef \
	-Wwrite-strings -Wno-unused-parameter
TREE_BASE = -O2 -ffunction-sections -fdata-sections -g \
	-fno-omit-frame-pointer -I$(TOP)
TREE_CFLAGS = $(STRICT) $(TREE_BASE)
BUILDDIR ?= $(TOP)/build
override BUILDDIR := $(abspath $(BUILDDIR))
include $(TOP)/mk/jobs.mk
