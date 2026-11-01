# swm-backup -- the backup VM's /init (doc/design-timemachine-place.md,
# "The backup VM"); static, for its initramfs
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
B = $(BUILDDIR)/bin/swm-backup

CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -O2 -g -fno-omit-frame-pointer
CFLAGS += -D_GNU_SOURCE -pthread -I../..
CFLAGS += -MMD -MP
LDFLAGS += -static -pthread -Wl,--gc-sections

# The bus's port, the agent's scan (lib/libbus/bus_port.c), the one
# beneath rule and the whole read and write (lib/libsession).
vpath bus_port.c ../../lib/libbus
vpath beneath.c ../../lib/libsession
vpath session_rw.c ../../lib/libsession
SRCS = main.c serve.c place.c bus_port.c beneath.c session_rw.c
OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))

PROG = $(B)/swm-backup

all: $(PROG)

$(B):
	mkdir -p $(B)

$(B)/%.o: %.c Makefile | $(B)
	$(CC) $(CFLAGS) -c -o $@ $<

$(PROG): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS)

-include $(wildcard $(B)/*.d)

clean:
	rm -rf $(B)

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
