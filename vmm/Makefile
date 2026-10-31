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

include ../mk/jobs.mk
CC ?= cc
CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -Wno-unused-parameter
CFLAGS += -g -fno-omit-frame-pointer
CFLAGS += -I..
CFLAGS += -pthread
LDFLAGS += -pthread
# The seccomp census build (seccomp_vmm.c): make vmm VMM_CENSUS=1.  The
# flag state is stamped into a file that is a prerequisite of the object
# that reads it, so toggling VMM_CENSUS rebuilds seccomp_vmm.o instead
# of silently keeping the last build's flavor — a census binary must
# never ship as the enforcing one.
ifdef VMM_CENSUS
CFLAGS += -DSWM_VMM_CENSUS
endif
# The PCI bus's test build (doc/design-vm-pci.md): make vmm VMM_PCI_TEST=1
# registers the entropy device at 00:01.0, the one function that proves
# the bus; the shipped VMM's bus 0 is empty.  Stamped as the census is,
# on the object that reads it, so a flip rebuilds main.o and a test
# binary never ships as the shipped one.
ifdef VMM_PCI_TEST
CFLAGS += -DSWM_VMM_PCI_TEST
endif

# Absolute, as the top Makefile passes it: a dependency file (-MMD)
# names its target as make names it, run from here or from the top.
BUILDDIR ?= ../build
override BUILDDIR := $(abspath $(BUILDDIR))
B = $(BUILDDIR)/vmm

ARCH := $(shell uname -m)

SRCS = main.c kvm.c acpi.c serial.c seccomp_vmm.c virtqueue.c virtio_console.c virtio_blk.c virtio_fs.c virtio_balloon.c virtio_gpu.c virtio_net.c fuse_srv.c pci.c virtio_pci.c virtio_rng.c
SRCS += vfio.c vgfx_trunk.c
ifeq ($(ARCH),x86_64)
SRCS += arch_x86_64.c
endif

OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))
# The digest lives in lib/libdigest and is compiled from there: the
# VMM links no library, so the source is shared, not an archive.  Its
# object is named apart from the vmm/sha256.o an older checkout's
# dependency file in build/ may still describe, so switching branches
# over a build never asks make for a source that moved.
OBJS += $(B)/digest_sha256.o
# The seccomp builder likewise, from lib/libsession, the switch the
# trunk's net device runs (-T) and the descriptor pass under it.
OBJS += $(B)/seccomp.o $(B)/net_switch.o $(B)/net_rec.o
# The guest's command-line grammar and the session uid fold: the VMM
# forwards a user only in the exact form the guest will accept.
OBJS += $(B)/fb_cmdline.o $(B)/session_uid.o
# The signed-blob resolver, shared with the launcher so both verify the
# same way; the VMM uses it only when run standalone (no monitor -k).
OBJS += $(B)/kernel_blob.o $(B)/beneath.o
# The in-process signify verifier the resolver calls: our glue (verify.c
# and file.c, our warnings) over the vendored OpenBSD ed25519 + sha512
# (compiled verbatim, upstream's warnings; see lib/libsignify/VENDOR), plus
# timingsafe_bcmp from libcompat since the VMM links no archive.  sha512.c
# is -DSHA512_SMALL; compat.h supplies the macros it and sha2.h use.
SIGDIR = ../lib/libsignify
SIGVENDOR = crypto_api fe25519 sc25519 mod_ge25519 mod_ed25519 sha512
OBJS += $(B)/verify.o $(B)/sigfile.o
OBJS += $(addprefix $(B)/sig_, $(addsuffix .o, $(SIGVENDOR)))
OBJS += $(B)/timingsafe.o
# -DVERIFYONLY drops the vendored sign/keypair code (and its arc4random_buf
# dependency) at the preprocessor: the VMM links no archive and does not
# gc-sections, so without this it would carry dead signing code.
SIGVCFLAGS = -I.. -I$(SIGDIR) -include $(SIGDIR)/compat.h \
    -DSHA512_SMALL -DVERIFYONLY -ffunction-sections -fdata-sections -g -w \
    -fPIE
PROG = $(B)/swm-vmm

# Static and position independent on every libc: under the monitor the
# VMM's root is empty, so there is no
# loader to find, and -static-pie keeps the ASLR plain -static gives up.
LDFLAGS += -static-pie
CFLAGS += -fPIE
READELF ?= readelf

# A musl build is the dom0's VMM, on the brk heap.
# musl's malloc maps memory, which the filter refuses, and has no
# mallopt to stop it; the vendored dlmalloc (VENDOR/, brk_malloc.h)
# replaces it by name.  virtio_fs.c's and virtio_gpu.c's glibc
# mallopt pins compile against brk_malloc.h there and are no-ops.
# A glibc build takes none of this and is the same binary as before.
MUSL := $(findstring musl,$(shell $(CC) -dumpmachine))
ifneq ($(MUSL),)
OBJS += $(B)/brk_malloc.o $(B)/brk_dlmalloc.o
$(B)/virtio_fs.o $(B)/virtio_gpu.o: CFLAGS += -include brk_malloc.h
endif
# -fno-builtin: this file IS malloc; gcc -O2 would turn its calloc into
# a call to calloc, that is, to itself.
BRKVCFLAGS = -I.. -include brk_malloc.h -DBRK_DLMALLOC_TU -fno-builtin -g -O2 -w \
    -fPIE

ifeq ($(ARCH),x86_64)
all: $(PROG)
else
all:
	@echo "vmm: no $(ARCH) backend yet, skipping"
endif

# A dynamic VMM would fail only at exec, with no loader in its root.
$(PROG): $(OBJS) | $(B)
	$(CC) $(LDFLAGS) -o $@.tmp $(OBJS) || { rm -f $@.tmp; exit 1; }
	@command -v $(READELF) > /dev/null || \
	    { echo "vmm: no $(READELF) to check $@" >&2; rm -f $@.tmp; exit 1; }
	@! $(READELF) -l $@.tmp | grep -q INTERP && \
	    ! $(READELF) -d $@.tmp | grep -qE 'NEEDED|TEXTREL' && \
	    $(READELF) -h $@.tmp | grep -q 'DYN ' || \
	    { echo "vmm: $@ is not static-pie" >&2; rm -f $@.tmp; exit 1; }
	mv $@.tmp $@

$(B)/digest_sha256.o: ../lib/libdigest/sha256.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/seccomp.o: ../lib/libsession/seccomp.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/net_switch.o: ../lib/libsession/net_switch.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/net_rec.o: ../lib/libsession/net_rec.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/fb_cmdline.o: ../kernel/fb_cmdline.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/session_uid.o: ../lib/libsession/session_uid.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/beneath.o: ../lib/libsession/beneath.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/kernel_blob.o: ../lib/libsession/kernel_blob.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/verify.o: $(SIGDIR)/verify.c Makefile | $(B)
	$(CC) $(CFLAGS) -I$(SIGDIR) -MMD -MP -c -o $@ $<

$(B)/sigfile.o: $(SIGDIR)/file.c Makefile | $(B)
	$(CC) $(CFLAGS) -I$(SIGDIR) -MMD -MP -c -o $@ $<

$(B)/sig_%.o: $(SIGDIR)/%.c Makefile | $(B)
	$(CC) $(SIGVCFLAGS) -MMD -MP -c -o $@ $<

$(B)/timingsafe.o: ../lib/libcompat/timingsafe.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

# The footer check value is ours, never time()'s (brk_malloc.h).
NM ?= nm
$(B)/brk_dlmalloc.o: VENDOR/malloc-2.8.6.c brk_malloc.h | $(B)
	$(CC) $(BRKVCFLAGS) -c -o $@.tmp VENDOR/malloc-2.8.6.c
	@if $(NM) -u $@.tmp | grep -qw time; then \
		echo "brk_dlmalloc.o calls time()" >&2; rm -f $@.tmp; exit 1; fi
	@$(NM) -u $@.tmp | grep -qw brk_malloc_seed || { \
		echo "brk_dlmalloc.o does not seed from brk_malloc_seed" >&2; \
		rm -f $@.tmp; exit 1; }
	mv $@.tmp $@

# The census flag is not a file dependency make can see on its own; a
# stamp whose name encodes it makes a flip change a prerequisite.
CENSUS_STAMP = $(B)/.census.$(if $(VMM_CENSUS),on,off)
$(CENSUS_STAMP): | $(B)
	rm -f $(B)/.census.on $(B)/.census.off
	touch $@
$(B)/seccomp_vmm.o: $(CENSUS_STAMP)
PCITEST_STAMP = $(B)/.pcitest.$(if $(VMM_PCI_TEST),on,off)
$(PCITEST_STAMP): | $(B)
	rm -f $(B)/.pcitest.on $(B)/.pcitest.off
	touch $@
$(B)/main.o: $(PCITEST_STAMP)

$(B)/%.o: %.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(OBJS:.o=.d)

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(PROG)
	rm -f $(B)/.pcitest.on $(B)/.pcitest.off
	rm -f $(B)/.census.on $(B)/.census.off $(B)/brk_dlmalloc.o.tmp
	rm -f $(B)/sha256.o $(B)/sha256.d	# orphan from before the rename

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
