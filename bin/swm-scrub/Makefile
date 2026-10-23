# swm-scrub -- the GPU scrub VM's /init; static, for its initramfs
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

include ../../mk/jobs.mk
CC ?= cc

# Absolute, as the top Makefile passes it: a dependency file (-MMD)
# names its target as make names it, run from here or from the top.
BUILDDIR ?= ../../build
override BUILDDIR := $(abspath $(BUILDDIR))

# The test build (doc/design-gpu-scrub.md, "check-scrub"): SCRUB_TEST names
# its mode, and it is built apart, with ivshmem's backend.  The shipped
# program is built with none.
SCRUB_MODES = report silent panic stale search
ifneq ($(SCRUB_TEST),)
ifeq ($(filter $(SCRUB_TEST),$(SCRUB_MODES)),)
$(error swm-scrub: SCRUB_TEST is one of: $(SCRUB_MODES))
endif
B = $(BUILDDIR)/bin/swm-scrub-test-$(SCRUB_TEST)
TEST_CFLAGS = -DSCRUB_TEST=$(firstword $(foreach i,1 2 3 4 5,$(if \
	$(filter $(SCRUB_TEST),$(word $(i),$(SCRUB_MODES))),$(i))))
TEST_SRCS = ivshmem.c
else
B = $(BUILDDIR)/bin/swm-scrub
endif

CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -O2 -g -fno-omit-frame-pointer
CFLAGS += -D_GNU_SOURCE -I../.. $(TEST_CFLAGS)
CFLAGS += -MMD -MP
LDFLAGS += -static -Wl,--gc-sections

# The bus's port, the agent's and swm-screen's scan (lib/libbus/bus_port.c).
vpath bus_port.c ../../lib/libbus
SRCS = main.c scrub.c ada.c pattern.c io.c bus_port.c $(TEST_SRCS)
OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))

PROG = $(B)/swm-scrub

all: $(PROG)

$(B):
	mkdir -p $(B)

$(B)/%.o: %.c Makefile | $(B)
	$(CC) $(CFLAGS) -c -o $@ $<

$(PROG): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS)

clean:
	rm -rf $(B)

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:

# Each object's headers, as the compiler saw them (-MMD).
-include $(wildcard $(B)/*.d)
