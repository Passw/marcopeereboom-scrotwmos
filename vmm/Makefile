# swm-vmm — direct kernel loader for guest sessions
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

CC ?= cc
CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -Wno-unused-parameter
CFLAGS += -g -fno-omit-frame-pointer
CFLAGS += -I..
CFLAGS += -pthread
LDFLAGS += -pthread

BUILDDIR ?= ../build
B = $(BUILDDIR)/vmm

ARCH := $(shell uname -m)

SRCS = main.c kvm.c acpi.c virtqueue.c virtio_console.c virtio_blk.c
ifeq ($(ARCH),x86_64)
SRCS += arch_x86_64.c
endif

OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))
# The digest lives in lib/libdigest and is compiled from there: the
# VMM links no library, so the source is shared, not an archive.
OBJS += $(B)/sha256.o
PROG = $(B)/swm-vmm

ifeq ($(ARCH),x86_64)
all: $(PROG)
else
all:
	@echo "vmm: no $(ARCH) backend yet, skipping"
endif

$(PROG): $(OBJS) | $(B)
	$(CC) $(LDFLAGS) -o $@ $(OBJS)

$(B)/sha256.o: ../lib/libdigest/sha256.c | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/%.o: %.c | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(OBJS:.o=.d)

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(PROG)

.PHONY: all clean
