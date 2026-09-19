# swmstub -- the M6 appliance EFI boot stub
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
# Freestanding EFI, built with the tree's own gcc and linked straight to a
# PE32+ EFI application by ld's i386pep emulation (the OpenBSD efiboot
# shape): -fPIC makes the code RIP-relative, ld emits the PE .reloc, and
# the firmware relocates -- so no objcopy, no linker script, no
# self-relocation, and no gnu-efi/EDK2 dependency.

CC ?= cc
LD ?= ld

# Strict as the rest of the tree; the freestanding flags are what make a
# hosted-libc-free EFI object: no red zone (firmware/interrupts), 2-byte
# wchar (UTF-16 strings), PIC (RIP-relative, no absolute relocs).
CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -Wno-unused-parameter
CFLAGS += -std=c11 -O2 -g
CFLAGS += -ffreestanding -fPIC -fshort-wchar -mno-red-zone
CFLAGS += -fno-stack-protector -fno-stack-check
# Keep gcc's loop-idiom pass from rewriting our own memset's byte loop
# into a call to memset -- infinite recursion in a -nostdlib image.
CFLAGS += -fno-tree-loop-distribute-patterns
# Keep the toolchain from emitting sections that would otherwise ride
# into the image (.comment, .eh_frame, .note.gnu.property) -- dead weight
# in a to-be-signed/measured blob, and .comment also trips a "below image
# base" ld warning that -Werror does not cover.  Suppress at the source
# instead of stripping after, so there is nothing to strip.
CFLAGS += -fno-ident -fno-asynchronous-unwind-tables -fcf-protection=none
CFLAGS += -Wa,-mx86-used-note=no

# EFI application subsystem (10), entry efi_main, base relocations on.
LDFLAGS += -m i386pep --subsystem=10 -e efi_main --dynamicbase -nostdlib -s

BUILDDIR ?= ../../build
B = $(BUILDDIR)/swmstub
PROG = $(B)/swmstub.efi

SRCS = swmstub.c rt.c esp.c
OBJS = $(B)/swmstub.o $(B)/rt.o $(B)/esp.o
HDRS = efi.h

all: $(PROG)

$(PROG): $(OBJS) | $(B)
	$(LD) $(LDFLAGS) $(OBJS) -o $@

$(B)/%.o: %.c $(HDRS) | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B):
	mkdir -p $@

clean:
	rm -f $(PROG) $(OBJS)

.PHONY: all clean
