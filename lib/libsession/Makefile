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

# session — namespace-based session isolation (Linux only)

include ../../mk/cc.mk
AR ?= ar
CFLAGS += $(TREE_CFLAGS)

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

# qemu's e1000e given whole (gpu.c's test row): a TEST release's
# alone, TEST_NIC=1 from the top Makefile's TEST dom0, so the appliance
# proofs' qemu has a network.  The default and a real release: none.
TEST_NIC ?= 0

# The clock's least floor (net_time.h): the build's own time, so a box
# whose RTC died boots no further back than its build -- within a STEP's
# year.  SOURCE_DATE_EPOCH first, as a reproducible build sets it, else
# the commit's; a tree with no history keeps the header's.  On the
# objects that include net_time.h alone: a new commit compiles them and
# nothing else (if_changed, mk/cc.mk).
NET_TIME_EPOCH ?= $(or $(SOURCE_DATE_EPOCH),$(shell git log -1 --format=%ct 2>/dev/null))
EPOCH_FLAGS := $(if $(NET_TIME_EPOCH),-DNET_TIME_FLOOR_MIN=$(NET_TIME_EPOCH)LL)

B = $(BUILDDIR)/lib/libsession
$(addprefix $(B)/,net_time.o privsep.o mon_sync.o net_relay.o): \
    CFLAGS += $(EPOCH_FLAGS)


SRCS = alert.c beneath.c session.c session_rw.c session_uid.c session_caps.c seccomp.c seccomp_app.c seccomp_dom0.c dbus.c driver.c driver_none.c driver_container.c driver_privsep.c helper_wire.c seat.c kernel_blob.c net_tap.c net_nat.c net_nl.c net_switch.c net_rec.c net_trunk.c net_agent.c gfxvm_agent.c gfxvm_jail.c mon_async.c mon_sync.c world_mark.c mon_gfx.c mon_gfxvm.c mon_screen.c mon_hang.c gpu_rom.c mon_probe.c mon_scrub.c mon_nicm.c mon_warm.c mon_netfw.c mon_wifi.c mon_log.c net_relay.c net_wifi.c dmcrypt.c monitor_keys.c dom0_fstab.c gpu.c gpu_top.c swap_part.c sysfs.c vfio_place.c net_dhcp.c net_dns.c net_ntp.c net_time.c mon_points.c points_hour.c backup_vm.c mon_place.c mon_tm.c qz.c stop_order.c seccomp_relay.c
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
SIGVCFLAGS = -w $(TREE_BASE) -I$(SIGDIR) -include $(SIGDIR)/compat.h \
    -DSHA512_SMALL -DVERIFYONLY
LIB = $(B)/libsession.a
# dom0's monitor, libtt's first host, an archive of its own above libtt
# (lib/libtt), which is above this one: monitor, libtt, session, in that
# order, and no archive needs one before it.
MONITOR = $(B)/libmonitor.a
MONITOR_OBJS = $(B)/privsep.o

all: $(LIB) $(MONITOR)

cmd_ar = rm -f $@ && $(AR) rcs $@ $(OBJS)
$(LIB): $(OBJS) FORCE
	$(call if_changed,ar)

$(MONITOR): private cmd_ar = rm -f $@ && $(AR) rcs $@ $(MONITOR_OBJS)
$(MONITOR): $(MONITOR_OBJS) FORCE
	$(call if_changed,ar)

DEPS = $(OBJS:.o=.d) $(MONITOR_OBJS:.o=.d)

cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/sha256.o: ../libdigest/sha256.c FORCE | $(B)
	$(call if_changed,cc)

$(B)/verify.o $(B)/sigfile.o: CFLAGS += -I$(SIGDIR)
$(B)/verify.o: $(SIGDIR)/verify.c FORCE | $(B)
	$(call if_changed,cc)

$(B)/sigfile.o: $(SIGDIR)/file.c FORCE | $(B)
	$(call if_changed,cc)

cmd_cc_sig = $(CC) $(SIGVCFLAGS) -MMD -MP -c -o $@ $<
$(B)/sig_%.o: $(SIGDIR)/%.c FORCE | $(B)
	$(call if_changed,cc_sig)

$(B)/%.o: %.c FORCE | $(B)
	$(call if_changed,cc)

-include $(DEPS)

# DOM0_DHCP is a flag too: net_dhcp.o is remade when it changes.
DHCP_STAMP = $(B)/.dom0-dhcp
$(DHCP_STAMP): dhcp-stamp | $(B)
	@printf '%s\n' '$(DOM0_DHCP)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(DOM0_DHCP)' > $@
dhcp-stamp:
$(B)/net_dhcp.o: $(DHCP_STAMP)

# TEST_NIC, qemu's e1000e row (gpu.c): its flag on gpu.o's command, which
# if_changed remakes it for.
ifeq ($(TEST_NIC),1)
$(B)/gpu.o: CFLAGS += -DGPU_TEST_NIC -DSWM_TEST_BUILD
endif


$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(MONITOR_OBJS) $(DEPS) $(LIB) $(MONITOR) $(OBJS:=.cmd) \
	    $(MONITOR_OBJS:=.cmd) $(LIB).cmd $(MONITOR).cmd

.PHONY: all clean dhcp-stamp

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
