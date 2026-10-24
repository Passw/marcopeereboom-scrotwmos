# session — namespace-based session isolation (Linux only)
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
AR ?= ar
CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -Wno-unused-parameter
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -g -fno-omit-frame-pointer
CFLAGS += -I../..

# The dom0 DHCP client (net_dhcp.c) is compiled in only with DOM0_DHCP=1,
# which the dom0 build (make musl-dom0) sets.  Without it net_dhcp.c is
# stubs: no DHCP code in the binary.
ifeq ($(DOM0_DHCP),1)
CFLAGS += -DSWM_DOM0_DHCP
endif

# A container on the host's own root (--rootfsislash-is-ok-with-me): a dev
# and test build's alone.  HOST_ROOTFS=1, the default, builds it in; the
# dom0 build (make musl-dom0) passes 0: the shipped PID 1 has no such flag.
HOST_ROOTFS ?= 1
ifeq ($(HOST_ROOTFS),1)
CFLAGS += -DSWM_HOST_ROOTFS
endif

# The clock's least floor (net_time.h): the build's own time, so a box
# whose RTC died boots no further back than its build -- within a STEP's
# year.  SOURCE_DATE_EPOCH first, as a reproducible build sets it, else
# the commit's; a tree with no history keeps the header's.
NET_TIME_EPOCH ?= $(or $(SOURCE_DATE_EPOCH),$(shell git log -1 --format=%ct 2>/dev/null))
ifneq ($(NET_TIME_EPOCH),)
CFLAGS += -DNET_TIME_FLOOR_MIN=$(NET_TIME_EPOCH)LL
endif

# Absolute, as the top Makefile passes it: a dependency file (-MMD)
# names its target as make names it, run from here or from the top.
BUILDDIR ?= ../../build
override BUILDDIR := $(abspath $(BUILDDIR))
B = $(BUILDDIR)/lib/libsession

# The measure's test build (gpu.h GPU_SHARED_ON): GPU_SHARED_TEST=1 gives
# VMs the shared paths, in a BUILDDIR of its own (regress's
# swm-wl-sharedtest), so the shipped and the dev build never have them.
# Built alone too, it is refused into the tree's build/ and into the
# dom0's build (HOST_ROOTFS=0, DOM0_DHCP=1, as make musl-dom0 passes);
# gpu.h says it at compile time (#warning, kept a warning here) and
# privsep_init at every start.
ifneq ($(filter-out 0,$(GPU_SHARED_TEST)),)
ifneq ($(GPU_SHARED_TEST),1)
$(error GPU_SHARED_TEST is 1 or unset, not '$(GPU_SHARED_TEST)')
endif
ifneq ($(HOST_ROOTFS)$(filter 1,$(DOM0_DHCP)),1)
$(error GPU_SHARED_TEST=1 is refused in the dom0's build \
    (HOST_ROOTFS=$(HOST_ROOTFS) DOM0_DHCP=$(DOM0_DHCP)))
endif
SHARED_REAL = $(or $(realpath $(1)),$(abspath $(1)))
ifeq ($(call SHARED_REAL,$(BUILDDIR)),$(call SHARED_REAL,$(CURDIR)/../../build))
$(error GPU_SHARED_TEST=1 builds into a BUILDDIR of its own only: \
    make -C regress swm-wl-sharedtest)
endif
CFLAGS += -DSWM_GPU_SHARED_TEST -Wno-error=cpp
endif

SRCS = alert.c session.c session_uid.c session_caps.c seccomp.c seccomp_app.c seccomp_dom0.c dbus.c driver.c driver_none.c driver_container.c driver_privsep.c helper_wire.c privsep.c seat.c kernel_blob.c net_tap.c net_nat.c net_nl.c net_uplink.c net_switch.c net_trunk.c net_agent.c gfxvm_agent.c gfxvm_jail.c mon_async.c mon_sync.c world_mark.c mon_gfx.c mon_gfxvm.c mon_screen.c mon_hang.c gpu_scrub.c gpu_rom.c mon_probe.c mon_scrub.c mon_log.c net_relay.c dmcrypt.c monitor_keys.c dom0_fstab.c gpu.c swap_part.c sysfs.c net_dhcp.c net_dns.c net_ntp.c net_time.c
OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))
# The digest, shared with the VMM as source (lib/libdigest).
OBJS += $(B)/sha256.o
# The in-process signify verifier kernel_blob.c uses: our glue (verify.c
# and file.c, the format it reads, built with our warnings) over the
# vendored OpenBSD ed25519 + sha512,
# which is compiled verbatim -- with upstream's warnings, not ours -- so
# the files stay byte-identical to lib/libsignify/VENDOR.  sha512.c is
# -DSHA512_SMALL for the self-contained C block; compat.h supplies the
# libc-internal macros it and sha2.h use.
SIGDIR = ../libsignify
SIGVENDOR = crypto_api fe25519 sc25519 mod_ge25519 mod_ed25519 sha512
OBJS += $(B)/verify.o $(B)/sigfile.o
OBJS += $(addprefix $(B)/sig_, $(addsuffix .o, $(SIGVENDOR)))
# -DVERIFYONLY drops the vendored sign/keypair code (and its arc4random_buf
# dependency) at the preprocessor, so the verifier carries verify only.
SIGVCFLAGS = -I../.. -I$(SIGDIR) -include $(SIGDIR)/compat.h \
    -DSHA512_SMALL -DVERIFYONLY -ffunction-sections -fdata-sections -g -w
LIB = $(B)/libsession.a

all: $(LIB)

$(LIB): $(OBJS)
	rm -f $@
	$(AR) rcs $@ $(OBJS)

DEPS = $(OBJS:.o=.d)

$(B)/sha256.o: ../libdigest/sha256.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/verify.o: $(SIGDIR)/verify.c Makefile | $(B)
	$(CC) $(CFLAGS) -I$(SIGDIR) -MMD -MP -c -o $@ $<

$(B)/sigfile.o: $(SIGDIR)/file.c Makefile | $(B)
	$(CC) $(CFLAGS) -I$(SIGDIR) -MMD -MP -c -o $@ $<

$(B)/sig_%.o: $(SIGDIR)/%.c Makefile | $(B)
	$(CC) $(SIGVCFLAGS) -MMD -MP -c -o $@ $<

$(B)/%.o: %.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(DEPS)

# DOM0_DHCP is a flag too: net_dhcp.o is remade when it changes.
DHCP_STAMP = $(B)/.dom0-dhcp
$(DHCP_STAMP): dhcp-stamp | $(B)
	@printf '%s\n' '$(DOM0_DHCP)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(DOM0_DHCP)' > $@
dhcp-stamp:
$(B)/net_dhcp.o: $(DHCP_STAMP)

# The epoch is a flag, which make does not see change: a stamp, written
# only when it does, rebuilds what reads NET_TIME_FLOOR_MIN (net_time.h).
EPOCH_STAMP = $(B)/.net-time-epoch
$(EPOCH_STAMP): epoch-stamp | $(B)
	@printf '%s\n' '$(NET_TIME_EPOCH)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(NET_TIME_EPOCH)' > $@
epoch-stamp:
$(addprefix $(B)/,net_time.o privsep.o mon_sync.o net_relay.o): $(EPOCH_STAMP)

# GPU_SHARED_TEST too, as vmm/Makefile's VMM_PCI_TEST: a stamp whose name
# says it, so a flip remakes what reads GPU_SHARED_ON.
SHARED_STAMP = $(B)/.gpu-shared.$(if $(filter 1,$(GPU_SHARED_TEST)),on,off)
$(SHARED_STAMP): | $(B)
	rm -f $(B)/.gpu-shared.on $(B)/.gpu-shared.off
	touch $@
$(B)/privsep.o: $(SHARED_STAMP)

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(DEPS) $(LIB)

.PHONY: all clean epoch-stamp dhcp-stamp

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
