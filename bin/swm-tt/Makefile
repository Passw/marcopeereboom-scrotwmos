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

# swm-tt -- ttvm's /init (doc/design-timemachine-place.md,
# "ttvm"); static, for its initramfs

include ../../mk/cc.mk
CFLAGS += $(TREE_CFLAGS)
CFLAGS += -D_GNU_SOURCE -pthread
LDFLAGS += -static -pthread -Wl,--gc-sections
# The bus's port, the agent's scan (lib/libbus/bus_port.c), the one
# beneath rule (lib/libsession) and the whole read and write
# (lib/libcompat).
SRCS = main.c ../../lib/libbus/bus_port.c ../../lib/libsession/beneath.c \
    ../../lib/libcompat/rw.c
PROG = swm-tt
# The place's own half of libtt (agent.c, serve.c, place.c): an archive,
# so only what main.c reaches links.
LDADD = $(BUILDDIR)/lib/libtt/libtt.a
DPADD = $(LDADD)
include ../../mk/bsd.prog.mk
