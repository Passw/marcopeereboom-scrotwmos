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
# nothing else (value_file, mk/cc.mk).
NET_TIME_EPOCH ?= $(or $(SOURCE_DATE_EPOCH),$(shell git log -1 --format=%ct 2>/dev/null))
EPOCH_FLAGS := $(if $(NET_TIME_EPOCH),-DNET_TIME_FLOOR_MIN=$(NET_TIME_EPOCH)LL)

LIB = session
SRCS = alert.c beneath.c job_record.c session.c session_rw.c session_uid.c session_caps.c seccomp.c seccomp_app.c seccomp_dom0.c dbus.c driver.c driver_none.c driver_container.c driver_privsep.c helper_wire.c seat.c kernel_blob.c net_tap.c net_nat.c net_nl.c net_switch.c net_rec.c net_trunk.c net_agent.c dev_agent.c gfxvm_agent.c gfxvm_jail.c mon_async.c mon_sync.c world_mark.c mon_gfx.c mon_gfxvm.c mon_screen.c mon_hang.c gpu_rom.c mon_probe.c mon_scrub.c mon_nicm.c mon_warm.c mon_netfw.c mon_wifi.c mon_log.c net_relay.c net_wifi.c dmcrypt.c swmdata.c mon_disk.c blkdisk.c monitor_keys.c dom0_fstab.c gpu.c gpu_top.c swap_part.c sysfs.c vfio_place.c net_dhcp.c net_dns.c net_ntp.c net_time.c mon_points.c points_hour.c backup_vm.c mon_place.c mon_tm.c qz.c sealed.c stop_order.c seccomp_relay.c
# The digest, shared with the VMM as source (lib/libdigest).
SRCS += ../libdigest/sha256.c
# The in-process signify verifier kernel_blob.c uses: our glue (verify.c
# and file.c, the format it reads, built with our warnings) over the
# vendored OpenBSD ed25519 + sha512,
# which is compiled verbatim -- with upstream's warnings, not ours -- so
# the files stay byte-identical to lib/libsignify/VENDOR.  sha512.c is
# -DSHA512_SMALL for the self-contained C block; compat.h supplies the
# libc-internal macros it and sha2.h use.
SIGDIR = ../libsignify
SIGVENDOR = crypto_api fe25519 sc25519 mod_ge25519 mod_ed25519 sha512
SRCS += $(SIGDIR)/verify.c
OBJS = $(B)/sigfile.o $(addprefix $(B)/sig_, $(addsuffix .o, $(SIGVENDOR)))
# -DVERIFYONLY drops the vendored sign/keypair code (and its arc4random_buf
# dependency) at the preprocessor, so the verifier carries verify only.
SIGVCFLAGS = -w $(TREE_BASE) -I$(SIGDIR) -include $(SIGDIR)/compat.h \
    -DSHA512_SMALL -DVERIFYONLY
include ../../mk/bsd.lib.mk

$(addprefix $(B)/,net_time.o privsep.o mon_sync.o net_relay.o): \
    CFLAGS += $(EPOCH_FLAGS)
$(addprefix $(B)/,net_time.o privsep.o mon_sync.o net_relay.o): \
    $(call value_file,$(B)/.epoch,EPOCH_FLAGS)

# dom0's monitor, libtt's first host, an archive of its own above libtt
# (lib/libtt), which is above this one: monitor, libtt, session, in that
# order, and no archive needs one before it.
MONITOR = $(B)/libmonitor.a
MONITOR_OBJS = $(B)/privsep.o
CLEANFILES += $(MONITOR) $(MONITOR_OBJS) $(MONITOR_OBJS:.o=.d)
all: $(MONITOR)
# HOST_ROOTFS is read by session.h and privsep.h: every object.
$(OBJS) $(MONITOR_OBJS): $(call value_file,$(B)/.host-rootfs,HOST_ROOTFS)
$(MONITOR): private cmd_ar = rm -f $@ && $(AR) rcs $@ $(MONITOR_OBJS)
$(MONITOR): $(MONITOR_OBJS) $(MKDEPS)
	$(cmd_ar)

$(B)/verify.o $(B)/sigfile.o: CFLAGS += -I$(SIGDIR)
$(B)/sigfile.o: $(SIGDIR)/file.c $(MKDEPS) | $(B)
	$(cmd_cc)

cmd_cc_sig = $(CC) $(SIGVCFLAGS) -MMD -MP -c -o $@ $<
$(B)/sig_%.o: $(SIGDIR)/%.c $(MKDEPS) | $(B)
	$(cmd_cc_sig)
# DOM0_DHCP is a flag too: net_dhcp.o is remade when it changes.
$(B)/net_dhcp.o: $(call value_file,$(B)/.dom0-dhcp,DOM0_DHCP)

# TEST_NIC, qemu's e1000e row (gpu.c): its flag on gpu.o, made again when
# it changes.
$(B)/gpu.o: $(call value_file,$(B)/.test-nic,TEST_NIC)
ifeq ($(TEST_NIC),1)
$(B)/gpu.o: CFLAGS += -DGPU_TEST_NIC -DSWM_TEST_BUILD
endif
