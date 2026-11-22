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
# mk/jobs.mk -- every core by default, for a make run here or from the
# top.  A -j on the command line, or one a parent make passes, wins.
# Each target's output is said whole as it ends (-O): jobs at once never
# interleave their lines; or each line's, with OUTPUT_SYNC=line set before
# this is read.  An -O given wins.
#
ifeq ($(filter -j%,$(MAKEFLAGS)),)
MAKEFLAGS += -j$(shell nproc)
endif
ifeq ($(filter -O% --output-sync%,$(MAKEFLAGS)),)
MAKEFLAGS += -O$(or $(OUTPUT_SYNC),target)
endif

#
# The host's X displays, which jobs at once share, here or in a suite
# (regress/Makefile).  An X server started out of a box, Xvfb by
# -displayfd or swm-wl's Xwayland, takes the lowest one free, and any
# number of them run at once (DISPLAY_ANY).  A session's
# xwayland-satellite, where its root has one (a container's), takes a
# fixed one, :<session uid % 1000> (bin/scrotwmd/main.c, xwl_start),
# which one of those may have taken: test_container_e2e runs while none
# of them does (DISPLAY_FIXED).
#
DISPLAY_ANY = flock -s /tmp/scrotwmos-display.lock
DISPLAY_FIXED = flock /tmp/scrotwmos-display.lock
