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

# swm-vmm — direct kernel loader for guest sessions
include ../mk/cc.mk
CFLAGS += $(TREE_CFLAGS)
CFLAGS += -pthread
LDFLAGS += -pthread

ARCH := $(shell uname -m)

PROG = swm-vmm
SRCS = main.c kvm.c acpi.c serial.c seccomp_vmm.c virtqueue.c virtio_console.c virtio_blk.c virtio_fs.c virtio_balloon.c virtio_gpu.c virtio_net.c fuse_srv.c pci.c virtio_pci.c virtio_rng.c
SRCS += vfio.c vgfx_trunk.c
ifeq ($(ARCH),x86_64)
SRCS += arch_x86_64.c
endif
# The VMM links no archive: what it shares is compiled from where it
# lives.  The digest, lib/libdigest's.
SRCS += ../lib/libdigest/sha256.c
# The seccomp builder, from lib/libsession, the switch the trunk's net
# device runs (-T) and the descriptor pass under it.
SRCS += ../lib/libsession/seccomp.c ../lib/libsession/net_switch.c \
	../lib/libsession/net_rec.c
# Where -A's functions sit in the guest, as the monitor names them too.
SRCS += ../lib/libsession/vfio_place.c
# The guest's command-line grammar and the session uid fold: the VMM
# forwards a user only in the exact form the guest will accept.
SRCS += ../kernel/fb_cmdline.c ../lib/libsession/session_uid.c
# The signed-blob resolver, shared with the launcher so both verify the
# same way; the VMM uses it only when run standalone (no monitor -k).
SRCS += ../lib/libsession/kernel_blob.c ../lib/libsession/beneath.c
# The in-process signify verifier the resolver calls: our glue (verify.c
# and file.c, our warnings) over the vendored OpenBSD ed25519 + sha512
# (compiled verbatim, upstream's warnings; see lib/libsignify/VENDOR), plus
# timingsafe_bcmp from libcompat.  sha512.c is -DSHA512_SMALL; compat.h
# supplies the macros it and sha2.h use.
SIGDIR = ../lib/libsignify
SIGVENDOR = crypto_api fe25519 sc25519 mod_ge25519 mod_ed25519 sha512
SRCS += $(SIGDIR)/verify.c
OBJS = $(B)/sigfile.o
OBJS += $(addprefix $(B)/sig_, $(addsuffix .o, $(SIGVENDOR)))
OBJS += $(B)/timingsafe.o
# -DVERIFYONLY drops the vendored sign/keypair code (and its arc4random_buf
# dependency) at the preprocessor: the VMM links no archive and does not
# gc-sections, so without this it would carry dead signing code.
SIGVCFLAGS = -w $(TREE_BASE) -I$(SIGDIR) -include $(SIGDIR)/compat.h \
    -DSHA512_SMALL -DVERIFYONLY -fPIE

# Static and position independent on every libc: under the monitor the
# VMM's root is empty, so there is no loader to find, and -static-pie keeps
# the ASLR plain -static gives up.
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
endif
# -fno-builtin: this file IS malloc; gcc -O2 would turn its calloc into
# a call to calloc, that is, to itself.
BRKVCFLAGS = -w $(TREE_BASE) -include brk_malloc.h -DBRK_DLMALLOC_TU \
    -fno-builtin -fPIE
CLEANFILES = $(B)/brk_dlmalloc.o.tmp

ifeq ($(ARCH),x86_64)
include ../mk/bsd.prog.mk
else
include ../mk/bsd.own.mk
all:
	@echo "vmm: no $(ARCH) backend yet, skipping"
endif

# The seccomp census build (seccomp_vmm.c): make vmm VMM_CENSUS=1.  The
# flag is on the object that reads it, and its value in a file the object
# names (value_file, mk/cc.mk), so toggling VMM_CENSUS rebuilds
# seccomp_vmm.o instead of silently keeping the last build's flavor — a
# census binary must never ship as the enforcing one.
$(B)/seccomp_vmm.o: CFLAGS += $(if $(VMM_CENSUS),-DSWM_VMM_CENSUS -DSWM_TEST_BUILD)
$(B)/seccomp_vmm.o: $(call value_file,$(B)/.census,VMM_CENSUS)
# The PCI bus's test build (doc/design-vm-pci.md): make vmm VMM_PCI_TEST=1
# registers the entropy device at 00:01.0, the one function that proves
# the bus; the shipped VMM's bus 0 is empty.  On main.o, the object that
# reads it, as the census is, so a flip rebuilds main.o and a test
# binary never ships as the shipped one.
$(B)/main.o: CFLAGS += $(if $(VMM_PCI_TEST),-DSWM_VMM_PCI_TEST -DSWM_TEST_BUILD)
$(B)/main.o: $(call value_file,$(B)/.pci-test,VMM_PCI_TEST)

ifneq ($(MUSL),)
$(B)/virtio_fs.o $(B)/virtio_gpu.o: CFLAGS += -include brk_malloc.h
endif

# A dynamic VMM would fail only at exec, with no loader in its root.
cmd_ld = $(CC) $(LDFLAGS) -o $@.tmp $(OBJS) || { rm -f $@.tmp; exit 1; }; \
	command -v $(READELF) > /dev/null || \
	{ echo "vmm: no $(READELF) to check $@" >&2; rm -f $@.tmp; exit 1; }; \
	! $(READELF) -l $@.tmp | grep -q INTERP && \
	! $(READELF) -d $@.tmp | grep -qE 'NEEDED|TEXTREL' && \
	$(READELF) -h $@.tmp | grep -q 'DYN ' || \
	{ echo "vmm: $@ is not static-pie" >&2; rm -f $@.tmp; exit 1; }; \
	mv $@.tmp $@

$(B)/verify.o $(B)/sigfile.o: CFLAGS += -I$(SIGDIR)
$(B)/sigfile.o: $(SIGDIR)/file.c $(MKDEPS) | $(B)
	$(cmd_cc)

cmd_cc_sig = $(CC) $(SIGVCFLAGS) -MMD -MP -c -o $@ $<
$(B)/sig_%.o: $(SIGDIR)/%.c $(MKDEPS) | $(B)
	$(cmd_cc_sig)

$(B)/timingsafe.o: ../lib/libcompat/timingsafe.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The footer check value is ours, never time()'s (brk_malloc.h).
NM ?= nm
cmd_cc_brk = $(CC) $(BRKVCFLAGS) -c -o $@.tmp VENDOR/malloc-2.8.6.c || exit 1; \
	if $(NM) -u $@.tmp | grep -qw time; then \
	echo "brk_dlmalloc.o calls time()" >&2; rm -f $@.tmp; exit 1; fi; \
	$(NM) -u $@.tmp | grep -qw brk_malloc_seed || { \
	echo "brk_dlmalloc.o does not seed from brk_malloc_seed" >&2; \
	rm -f $@.tmp; exit 1; }; \
	mv $@.tmp $@
$(B)/brk_dlmalloc.o: VENDOR/malloc-2.8.6.c brk_malloc.h $(MKDEPS) | $(B)
	$(cmd_cc_brk)
