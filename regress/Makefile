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

# Tests for scrotwmos

include ../mk/cc.mk
include ../lib/libtpm/libtpm.mk
CFLAGS += $(TREE_CFLAGS)
LDFLAGS += -Wl,--gc-sections -Wl,-z,now

# The invoking desktop's spectrwm variables must not reach a test: with
# SWM_STARTED set swm-x11 reads its start as a re-exec and skips every
# autorun (its restart marker crosses the exec in the environment, so a
# WM started inside a desktop inherits it), and LD_PRELOAD loads
# libswmhack into what is under test (tally.sh drops them for a suite
# run by hand).  swm-wl reads neither; test_win_free sets the marker to
# prove it.
unexport SWM_STARTED SWM_RESTART LD_PRELOAD

B = $(BUILDDIR)/regress
RO = $(B)/obj

WL_CFLAGS = $(call once,WL_CFLAGS,pkg-config --cflags wayland-client 2>/dev/null)
WL_LIBS = $(call once,WL_LIBS,pkg-config --libs wayland-client 2>/dev/null)

LIBSWM = $(BUILDDIR)/lib/libswm/libswm.a
LIBBUS = $(BUILDDIR)/lib/libbus/libbus.a
LIBSESSION = $(BUILDDIR)/lib/libsession/libsession.a
# dom0's monitor (privsep.o) and libtt, above libsession: a link that
# takes the monitor takes libtt and libsession after it, in that order.
LIBMONITOR = $(BUILDDIR)/lib/libsession/libmonitor.a
LIBTT = $(BUILDDIR)/lib/libtt/libtt.a
LIBCOMPAT = $(BUILDDIR)/lib/libcompat/libcompat.a
LIBKEYS = $(BUILDDIR)/lib/libkeys/libkeys.a
# mon_points.c and the hour's code it uses, one list for each link line.
MON_POINTS_SRCS = ../lib/libsession/mon_points.c ../lib/libsession/points_hour.c
COMPAT = -L$(BUILDDIR)/lib/libcompat -lcompat

TESTS = $(B)/test_libswm $(B)/test_e2elib $(B)/test_safe_text $(B)/test_panel_gate $(B)/test_f11_screen $(B)/test_f2_engine $(B)/test_fscreen $(B)/test_f6_io $(B)/test_f7_detail $(B)/test_f9_table $(B)/test_wl_answer $(B)/test_dev_agent $(B)/test_nl_redirect $(B)/test_uplink_bench \
	$(B)/test_alert $(B)/test_mon_hang $(B)/test_mon_scrub $(B)/test_mon_warm \
	$(B)/test_gpu_rom \
	$(B)/test_frame_copy $(B)/test_chromium_flags $(B)/test_chromium_lock \
	$(B)/test_spawn_cmd \
	$(B)/test_web_listen \
	$(B)/test_vm_d0 \
	$(B)/test_gpu_cfg $(B)/test_fbuf \
	$(B)/test_vm_frames \
	$(B)/test_frame_give \
	$(B)/test_stop_order \
	$(B)/test_screen_draw \
	$(B)/test_wl_scene \
	$(B)/test_wl_screen \
	$(B)/test_screen \
	$(B)/test_guest_frame $(B)/test_guest_gpu $(B)/test_guest_fb \
	$(B)/test_guest_mesa \
	$(B)/test_guest_nvver \
	$(B)/test_guru_set \
	$(B)/test_conflex $(B)/test_answer \
	$(B)/test_plan \
	$(B)/test_disk $(B)/test_execute $(B)/test_vm_conf $(B)/test_vm_nic $(B)/test_vm_addr $(B)/test_vm_top $(B)/test_vm_deps $(B)/test_vm_image_fedora $(B)/test_vm_build $(B)/test_vm_range $(B)/test_ct $(B)/test_vm_ns $(B)/test_vm_image_openbsd $(B)/test_keys $(B)/test_keys_layout $(B)/test_keys_place $(B)/test_firmware \
	$(B)/test_media_done $(B)/test_tpm2
BUS_TESTS = $(B)/test_bus_msg $(B)/test_bus_conn
SESSION_TESTS = $(B)/test_session $(B)/test_dom0_paths $(B)/test_driver $(B)/test_helper_wire $(B)/test_seat $(B)/test_net_tap $(B)/test_net_nat $(B)/test_net_router $(B)/test_net_isolation $(B)/test_byol_ctr_net $(B)/test_net_dns $(B)/test_net_time $(B)/test_swap_part $(B)/test_swm_ntp $(B)/test_net_switch $(B)/test_net_trunk $(B)/test_mon_sync $(B)/test_mon_async $(B)/test_mon_gfx $(B)/test_dom0_floor $(B)/test_mon_gfxvm $(B)/test_mon_screen $(B)/test_mon_log $(B)/test_mon_netfw $(B)/test_net_wifi $(B)/test_mon_wifi $(B)/test_gpu_top $(B)/test_mon_points $(B)/test_mon_tm $(B)/test_qz $(B)/test_libtt $(B)/test_mon_place_wire $(B)/test_backup_place $(B)/test_backup_wire $(B)/test_points_root $(B)/test_libtt_root $(B)/test_net_dhcp $(B)/test_dmcrypt $(B)/test_monitor_keys $(B)/test_provision $(B)/test_appliance $(B)/test_appliance_release
NET_DHCP = $(B)/net_dhcp_run $(B)/dhcp_serve $(B)/ntp_serve $(B)/ntp_launch $(B)/test_dhcp_link $(B)/test_net_dhcp_wire
SCROTWMD_TESTS = $(B)/test_shm_alloc $(B)/test_gkms
ISOLATION_TESTS = $(B)/test_isolation

# End-to-end tests — require scrotwmd + wl_test_client, no GPU.
E2E_TESTS = $(B)/test_e2e

# The VMM's and the agent's pieces that need no KVM: the virtio-mmio
# device models (console, block) driven like the Linux driver, the
# ACPI tables read back like a kernel, the digest against the FIPS
# examples, the seccomp builder against a real filter, the
# pixel-window hand-off, and the guest's cmdline, count and
# module-list parsers, and the brk heap under the VMM's own
# filter.  They run on every arch, including the ones with no VMM.
VMM_TESTS = $(B)/test_virtqueue $(B)/test_vgpu $(B)/test_vgfx $(B)/test_vgfx_i915 $(B)/test_vgfx_vkr $(B)/test_vgfx_vkr_gfxvm $(B)/test_vcon $(B)/test_vmm_serial $(B)/test_vblk $(B)/test_vballoon $(B)/test_vnet $(B)/test_vgfx_trunk $(B)/test_gfxvm_agent $(B)/test_gfxvm_map $(B)/test_vfs_fuse $(B)/test_virtio_fs $(B)/test_acpi $(B)/test_pci $(B)/test_vrng $(B)/test_sha256 $(B)/test_seccomp $(B)/test_vmm_fb $(B)/test_fb_cmdline $(B)/test_resolv $(B)/test_count $(B)/test_modules $(B)/test_osrelease $(B)/test_vmm_brk

# The halt reaching a guest that never exits: /dev/kvm and the x86_64
# backend, so only check-kernel builds it, and only there.
ifeq ($(shell uname -m),x86_64)
KVM_TESTS = $(B)/test_vmm_halt
# The bzImage loader: the x86_64 backend, but no KVM, so `check` runs it.
X86_TESTS = $(B)/test_vmm_load $(B)/test_vfio
endif

# Namespace tests require CAP_SYS_ADMIN to run; `check` builds them but
# runs none.  ns_verifier links -static (needs a static libc), so only
# check-ns builds it.
NS_TESTS = $(B)/test_ns_security $(B)/ns_verifier $(B)/test_launch_app $(B)/test_session_ns
NS_CHECK = $(B)/test_ns_security $(B)/test_launch_app $(B)/test_session_ns

all: $(TESTS) $(BUS_TESTS) $(SESSION_TESTS) $(SCROTWMD_TESTS) $(ISOLATION_TESTS) $(NS_CHECK) $(VMM_TESTS) $(B)/dmcrypt_luks_probe $(B)/keys_data_key_file $(B)/keys_open_disk $(B)/handoff_scan

# Each archive a suite links is its library's own make, as the top
# Makefile's: a suite made alone (make -C regress test_x) links the
# library as its sources are now, not as the last make of the tree left
# it.  The library's make decides what is out of date and writes the
# archive only when it is out of date, so one with nothing to do relinks
# no suite, and says nothing (-s): its compiles say their commands and
# its errors show.  After all: the
# first rule is the default goal.
$(LIBSWM) $(LIBBUS) $(LIBSESSION) $(LIBCOMPAT) $(LIBKEYS): FORCE
	@$(MAKE) -s --no-print-directory -C ../lib/$(basename $(@F)) \
	    BUILDDIR=$(BUILDDIR)

# A suite is its own source and the tally, built as one with the sources
# it compiles, the objects and archives it links and what it waits for,
# each on a line of its own; a flag of its own is a private variable
# there, kept from its prerequisites.  A suite with a link of its own
# keeps its own recipe.  Each is made again when a prerequisite is newer,
# this Makefile among them (MKDEPS, mk/cc.mk).
UBSAN = -fsanitize=undefined -fsanitize-trap=undefined
$(B)/test_%: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(filter %.a,$^) \
	    $(LDLIBS)
$(B)/test_%: test_%.c $(RO)/tally.o $(MKDEPS) | $(B)
	$(cmd_cc)

# -D_GNU_SOURCE: asprintf(3) behind ALLOCSTR in swm_internal.h, which
# these include; see lib/libswm/Makefile.  A key name resolves through
# libswm's keysym.c, which is xkbcommon's.
KEYSYM =	$(call once,KEYSYM,pkg-config --libs xkbcommon)
$(B)/test_safe_text: ../lib/libswm/safe_text.c ../lib/libswm/safe_text.h
$(B)/test_safe_text: private CFLAGS += $(UBSAN)

# The dom0's alert codes, against share/man/man7/scrotwmos.7's list.
$(B)/test_alert: ../lib/libsession/alert.c ../lib/libsession/alert.h
$(B)/test_alert: private CFLAGS += $(UBSAN)

# Copy mode's read that never waits (bin/scrotwmd/frame_copy.c), on
# fake GL: no GL, no wlroots.
$(B)/test_frame_copy: ../bin/scrotwmd/frame_copy.c \
    ../bin/scrotwmd/frame_copy.h
$(B)/test_frame_copy: private CFLAGS += $(UBSAN)

# A session's programs stopped in order (lib/libsession/stop_order.c),
# a reaper's under its own filter (lib/libsession/seccomp_relay.c).
$(B)/test_stop_order: ../lib/libsession/stop_order.c \
    ../lib/libsession/stop_order.h ../lib/libsession/seccomp_relay.c \
    ../lib/libsession/seccomp_relay.h ../lib/libsession/seccomp.c \
    ../lib/libsession/seccomp.h
$(B)/test_stop_order: private CFLAGS += -D_GNU_SOURCE $(UBSAN)

# The root's Chromium flags' shape (bin/scrotwmd/chromium_flags.c).
$(B)/test_chromium_flags: ../bin/scrotwmd/chromium_flags.c \
    ../bin/scrotwmd/chromium_flags.h
$(B)/test_chromium_flags: private CFLAGS += $(UBSAN)

# A spawn's command, exec'd when simple (bin/scrotwmd/spawn_cmd.c).
$(B)/test_spawn_cmd: ../bin/scrotwmd/spawn_cmd.c ../bin/scrotwmd/spawn_cmd.h
$(B)/test_spawn_cmd: private CFLAGS += $(UBSAN)

# swm-web's shells, the user's alone: loopback, and its own pages.
$(B)/test_web_listen: private CFLAGS += $(UBSAN)

# The profile's stale lock (bin/scrotwmd/chromium_flags.c), on a fake home.
$(B)/test_chromium_lock: ../bin/scrotwmd/chromium_flags.c \
    ../bin/scrotwmd/chromium_flags.h
$(B)/test_chromium_lock: private CFLAGS += $(UBSAN)

# A held GPU's ROM record and note.
$(B)/test_gpu_rom: $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT)

# The monitor's hand-off of a held GPU: its
# cycle on a fake sysroot, clock and children.
$(B)/test_mon_scrub: $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT)

# The VMs' blobs warmed into the page cache: the launch's order out of an
# index, a blob read by no link, the child on a fake store.
$(B)/test_mon_warm: ../lib/libsession/mon_warm.c ../lib/libsession/mon_warm.h $(LIBCOMPAT)
$(B)/test_mon_warm: private CFLAGS += $(UBSAN)

# GPU hang blame's parser and join on the fixture records in mon_hang/,
# and its owner map on a fake proc tree.
$(B)/test_mon_hang: ../lib/libsession/mon_hang.c \
    ../lib/libsession/session.h ../lib/libsession/mon_hang.h
$(B)/test_mon_hang: private CFLAGS += -DREGRESS_DIR=\"$(CURDIR)\" $(UBSAN)

# dom0's frame buffers: the checks on real descriptors, the rate, the
# state table; dom0's layout and its make, against iris's through GBM
# on this box's i915; under UBSan, trapping.
$(B)/test_fbuf: ../bin/swm-wl/wl_fbuf.c ../bin/swm-wl/wl_fbuf.h
$(B)/test_fbuf: private CFLAGS += -D_GNU_SOURCE $$(pkg-config --cflags \
    libdrm gbm) $(UBSAN)
$(B)/test_fbuf: private LDLIBS += $$(pkg-config --libs gbm libdrm)

# dom0's end of a VM's frame channel (wl_fchan.c), on a fake channel;
# swm_frame_clip from libswm.
$(B)/test_vm_frames: ../bin/swm-wl/wl_fchan.c ../lib/libsession/net_rec.c \
    ../bin/swm-wl/wl_fbuf.c $(LIBSWM) ../bin/swm-wl/wl_fchan.h \
    ../bin/swm-wl/wl_fbuf.h ../vmm/vgpu_frame.h
$(B)/test_vm_frames: private CFLAGS += -D_GNU_SOURCE $$(pkg-config --cflags \
    libdrm) $(UBSAN)
$(B)/test_vm_frames: private LDLIBS += $$(pkg-config --libs libdrm)

# What a container's scrotwmd keeps of the buffers dom0 gives
# (frame_give.c), each buffer a pipe.
$(B)/test_frame_give: ../bin/scrotwmd/frame_give.c $(LIBBUS) \
    ../bin/scrotwmd/frame_give.h
$(B)/test_frame_give: private CFLAGS += -D_GNU_SOURCE $(UBSAN)

# A VM's scrotwmd sending its frames as dma-bufs (guest_frame.c), on
# fakes of the guest's DRM: libdrm's calls are the test's own, so no
# -ldrm.
$(B)/test_guest_frame: ../bin/scrotwmd/guest_frame.c \
    ../bin/scrotwmd/guest_frame.h
$(B)/test_guest_frame: private CFLAGS += -D_GNU_SOURCE $(shell pkg-config \
    --cflags libdrm) $(UBSAN)

# A VM's GPU path and PID 1's render node (guest_gpu.c), on fakes of
# the guest's DRM, of fstat, which says a file of the fake /dev/dri is
# a device, and of fchmodat2 and fchownat, which record what PID 1 asks
# of a node an unprivileged test cannot give away: libdrm's calls and
# guest_say are the test's own.
$(B)/test_vm_d0: vm_d0_strip.c vm_d0.h
$(B)/test_vm_d0: private CFLAGS += $(UBSAN)

$(B)/test_guest_gpu: ../bin/scrotwmd/guest_gpu.c ../bin/scrotwmd/guest_gpu.h
$(B)/test_guest_gpu: private CFLAGS += -D_GNU_SOURCE $(shell pkg-config \
    --cflags libdrm) $(UBSAN)
$(B)/test_guest_gpu: private LDLIBS += \
    -Wl,--wrap=fstat,--wrap=syscall,--wrap=fchownat

# Which card0 takes PID 1's frames (ggpu_fb_card), on a fake DRM.
$(B)/test_guest_fb: ../bin/scrotwmd/guest_gpu.c ../bin/scrotwmd/guest_gpu.h
$(B)/test_guest_fb: private CFLAGS += -D_GNU_SOURCE $(shell pkg-config \
    --cflags libdrm) $(UBSAN)

# PID 1's overlay of the guest's Mesa (guest_mesa.c), on a fake initramfs
# and fake roots, each a tmpfs of a user and mount namespace of the
# test's own: libdrm's calls and guest_say are the test's own.
$(B)/test_guest_mesa: ../bin/scrotwmd/guest_mesa.c \
    ../bin/scrotwmd/guest_gpu.c ../bin/scrotwmd/guest_mesa.h \
    ../bin/scrotwmd/guest_gpu.h
$(B)/test_guest_mesa: private CFLAGS += -D_GNU_SOURCE $(shell pkg-config \
    --cflags libdrm) $(UBSAN)

# PID 1's part of NVIDIA's stack (guest_nv.c), on a fake proc
# and fake roots; its device files made only as root.
$(B)/test_guest_nvver: ../bin/scrotwmd/guest_nv.c \
    ../bin/scrotwmd/guest_file.c $(LIBCOMPAT) ../bin/scrotwmd/guest_nv.h
$(B)/test_guest_nvver: private CFLAGS += -D_GNU_SOURCE $(UBSAN)

# The gate's config reader under UBSan, trapping: no read past its buffer.
$(B)/test_gpu_cfg: ../lib/libsession/gpu.c ../lib/libsession/sysfs.c \
    ../lib/libsession/beneath.c ../lib/libsession/vfio_place.c $(LIBCOMPAT) \
    ../lib/libsession/gpu.h
$(B)/test_gpu_cfg: private CFLAGS += $(UBSAN)
$(B)/test_gpu_cfg: private LDLIBS += -Wl,--wrap=pread


# The guru's set: what waits to be shown, what goes when it is full.
$(B)/test_guru_set: ../bin/swm-wl/guru_set.c ../lib/libsession/alert.c \
    $(LIBCOMPAT) ../bin/swm-wl/guru_set.h
$(B)/test_guru_set: private CFLAGS += $(UBSAN)

$(B)/test_libswm: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_libswm.c $(RO)/tally.o stubs.c $(LIBSWM) $(COMPAT) $(KEYSYM)
$(B)/test_libswm: test_libswm.c $(RO)/tally.o stubs.c $(LIBSWM) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# Loads a configuration the way the compositor does (test_appliance).
$(B)/conf_check: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) $(TA_MAP) -o $@ conf_check.c stubs.c $(LIBSWM) $(COMPAT) $(KEYSYM)
$(B)/conf_check: conf_check.c stubs.c $(LIBSWM) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)
	@$(call keep_cmd,$(cmd_cc))

# The config-idiom lexer, linked against conflex.c alone — no libswm, no
# compositor.  The short link line is the standing proof of the split.
$(B)/test_conflex: ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c \
    ../lib/libswm/conflex.h ../lib/libcompat/fparseln.h
$(B)/test_conflex: private CFLAGS += -D_GNU_SOURCE

# The install answer-file parser, on answer.c + the shared lexer alone —
# no compositor, no libswm archive.
$(B)/test_answer: ../installer/answer.c ../lib/libswm/conflex.c \
    ../lib/libcompat/fparseln.c ../lib/libsession/points_hour.c \
    ../lib/libkeys/keys_layout.c \
    ../installer/install.h \
    ../lib/libswm/conflex.h ../lib/libcompat/fparseln.h
$(B)/test_answer: private CFLAGS += -D_GNU_SOURCE

# The install plan, a pure function of answer + disk: computed and
# checked with no disk touched.  Links plan.c + answer.c + conflex.c.
$(B)/test_plan: ../installer/plan.c ../installer/answer.c \
    ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c \
    ../lib/libsession/points_hour.c \
    ../lib/libkeys/keys_layout.c \
    ../installer/install.h ../lib/libswm/conflex.h ../lib/libcompat/fparseln.h
$(B)/test_plan: private CFLAGS += -D_GNU_SOURCE

# Disk selection against a fixture /sys/block.  Links disk.c alone.
$(B)/test_disk: ../installer/disk.c $(LIBSESSION) $(LIBCOMPAT) \
    ../installer/install.h
$(B)/test_disk: private CFLAGS += -D_GNU_SOURCE

# The plan executor's mechanics (write, exec, stop-on-fail, stdin), no
# disk.  Links execute.c (and plan.c for plan_free).
$(B)/test_execute: ../installer/execute.c ../installer/plan.c \
    ../lib/libsession/beneath.c $(LIBCOMPAT) ../installer/install.h
$(B)/test_execute: private CFLAGS += -D_GNU_SOURCE

# swmtool vm's readers, a VM's YAML (libyaml's events) and QMP's lines, on
# vm_conf.c and vm_qmp.c alone (vm_nic.c the forward's words), under UBSan.
$(B)/test_vm_conf: ../installer/vm_conf.c ../installer/vm_qmp.c ../installer/vm.h \
    ../installer/vm_nic.c ../installer/ct.h ../installer/sv.h \
    ../lib/libsession/net_nat.h
$(B)/test_vm_conf: private CFLAGS += -D_GNU_SOURCE $(UBSAN)
$(B)/test_vm_conf: private LDLIBS += -lyaml

# A VM's NICs (vm_nic.c): -n's words, the YAML's nic lines and qemu's
# words of them, the address on a bridge picked, the seed's words, the
# forwards; on vm_nic.c and vm_conf.c alone.
$(B)/test_vm_nic: ../installer/vm_nic.c ../installer/vm_conf.c \
    ../installer/vm.h ../installer/ct.h ../installer/sv.h \
    ../lib/libsession/net_nat.h
$(B)/test_vm_nic: private CFLAGS += -D_GNU_SOURCE $(UBSAN)
$(B)/test_vm_nic: private LDLIBS += -lyaml

# swmtool vm image build fedora-45's pieces (vm_recipe.c), offline;
# vm_image_fedora/'s files as the installer's make bakes them in (its
# vm_files.c), and gpgv on the fixtures.
VM_FILES_C = $(BUILDDIR)/installer/obj/vm_files.c
$(VM_FILES_C): FORCE
	cd ../installer && $(MAKE) BUILDDIR=$(abspath $(BUILDDIR)) $(abspath $@)
$(B)/test_vm_image_fedora: ../installer/vm_recipe.c $(VM_FILES_C) \
    ../lib/libcompat/rw.c ../lib/libdigest/sha256.c ../installer/vm.h \
    test_vm_image_fedora.keyring \
    test_vm_image_fedora.sum test_vm_image_fedora.sumbad \
    test_vm_image_fedora.f45sum
$(B)/test_vm_image_fedora: private CFLAGS += -D_GNU_SOURCE $(UBSAN) -DTEST_DIR=\"$(CURDIR)\"

# vmb_build after its work (vm_image_fedora.c): a link the work leaves
# where the log or the disk goes refused, never followed; the pieces of
# other files it calls are the test's own.
$(B)/test_vm_build: ../installer/vm_image_fedora.c ../installer/vm_recipe.c \
    ../lib/libsession/beneath.c \
    $(VM_FILES_C) ../lib/libcompat/rw.c ../lib/libdigest/sha256.c \
    ../installer/vm.h
$(B)/test_vm_build: private CFLAGS += -D_GNU_SOURCE $(UBSAN)

# swmtool vm image build openbsd-8.0's pieces (vm_recipe_openbsd.c) and
# vm_recipe.c's serve of its paths, offline; SHA256.sig through libsignify's
# verifier over the vendored objects swmtool's make built, as swmtool
# links them, the fixtures signed by a test key.
VMO_SIG = ../lib/libsignify/verify.c ../lib/libsignify/file.c \
	../lib/libcompat/timingsafe.c \
	$(addprefix $(BUILDDIR)/installer/obj/sig_, crypto_api.o fe25519.o \
	sc25519.o mod_ge25519.o mod_ed25519.o sha512.o)
$(B)/test_vm_image_openbsd: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(VMO_SIG)
$(B)/test_vm_image_openbsd: ../installer/vm_recipe_openbsd.c \
    ../installer/vm_recipe.c $(VM_FILES_C) ../lib/libcompat/rw.c \
    ../lib/libdigest/sha256.c ../installer/vm.h $(BUILDDIR)/installer/swmtool \
    test_vm_image_openbsd.pub test_vm_image_openbsd.sig \
    test_vm_image_openbsd.sigbad test_vm_image_openbsd.sigother \
    test_vm_image_openbsd.sigshort test_vm_image_openbsd.json \
    test_vm_image_openbsd.uefi test_vm_image_openbsd.bios
$(B)/test_vm_image_openbsd: private CFLAGS += -D_GNU_SOURCE $(UBSAN) -DTEST_DIR=\"$(CURDIR)\"

# swmtool vm list's lan0 address: the kernel's neighbour messages
# (net_nl.c) made here, a MAC's newest.
$(B)/test_vm_addr: ../lib/libsession/net_nl.c ../installer/vm.h \
    ../lib/libsession/net_nl.h ../lib/libsession/net_nat.h
$(B)/test_vm_addr: private CFLAGS += -D_GNU_SOURCE $(UBSAN)

# swmtool vm top's numbers and screen (vm_fmt.c) on fake /proc lines and
# recorded query-blockstats replies (vm_qmp.c), its taps (vm_net.c) on a
# fake /proc and sysfs tree, its sizes libcompat's humanize_number; its
# frames against test_vm_top.screen.
$(B)/test_vm_top: ../installer/vm_fmt.c ../installer/vm_qmp.c \
    ../installer/vm_net.c ../lib/libsession/sysfs.c \
    ../lib/libsession/beneath.c ../lib/libcompat/humanize_number.c \
    ../installer/vm.h ../lib/libsession/sysfs.h \
    ../lib/libcompat/humanize_number.h test_vm_top.blockstats test_vm_top.screen
$(B)/test_vm_top: private CFLAGS += -D_GNU_SOURCE $(UBSAN) -DTEST_DIR=\"$(CURDIR)\"

# swmtool vm's host check (vm_deps.c): fake PATHs and a sandbox root
# under /var/tmp, the dirs made beneath it; swmtool's refusal not root.
$(B)/test_vm_deps: ../installer/vm_deps.c ../lib/libsession/beneath.c \
    ../installer/vm.h ../installer/ct.h ../installer/sv.h \
    ../lib/libsession/beneath.h $(BUILDDIR)/installer/swmtool
$(B)/test_vm_deps: private CFLAGS += -D_GNU_SOURCE $(UBSAN) \
    -DSWMTOOL=\"$(abspath $(BUILDDIR))/installer/swmtool\"

# The build range (VM_RANGE): vm_range_scan (vm_deps.c) on fixture words,
# its laying by swmtool fill byol-vm-range on a sandbox root, and swmtool's
# refusal of none, or a bad one, bound over /etc/subuid and /etc/subgid.
$(B)/test_vm_range: ../installer/vm_deps.c ../lib/libsession/beneath.c \
    ../installer/vm.h ../installer/ct.h ../installer/sv.h \
    ../lib/libsession/beneath.h $(BUILDDIR)/installer/swmtool
$(B)/test_vm_range: private CFLAGS += -D_GNU_SOURCE $(UBSAN) \
    -DSWMTOOL=\"$(abspath $(BUILDDIR))/installer/swmtool\"

# swmtool ct with no privilege: a container's YAML (ct_conf_parse), its
# range (ct_range_scan), its service's files (sv_lay) in a sandbox, and
# swmtool ct's usage and refusals.
$(B)/test_ct: ../installer/vm_conf.c ../installer/vm_deps.c ../installer/ct_sum.c \
    ../installer/ct_quota.c \
    ../lib/libdigest/sha256.c ../lib/libdigest/sha256.h \
    ../installer/vm_nic.c ../lib/libsession/net_nat.h \
    ../installer/sv.c ../lib/libsession/beneath.c ../lib/libcompat/rw.c \
    ../lib/libsession/seccomp.c ../lib/libsession/seccomp.h \
    ../installer/ct.h ../installer/sv.h ../installer/vm.h \
    ../lib/libsession/beneath.h ../lib/libcompat/rw.h \
    $(BUILDDIR)/installer/swmtool
$(B)/test_ct: private CFLAGS += -D_GNU_SOURCE $(UBSAN) \
    -DSWMTOOL=\"$(abspath $(BUILDDIR))/installer/swmtool\"
$(B)/test_ct: private LDLIBS += -lyaml

# The build range's work for real (vm_range.c under vmb_build), the test
# again as root of a user and mount namespace of its own: its maps, ids,
# no tty, Landlock's hold on its writes; a KVM build's kvm group and
# /dev/kvm; w out of other users' reach (vmb_gate); ids not mapped, or no
# kvm group, or no POSIX ACL, refused.
$(B)/test_vm_ns: ../installer/vm_range.c ../installer/vm_image_fedora.c \
    ../installer/vm_recipe.c ../installer/vm_deps.c ../installer/vm_net.c \
    ../lib/libsession/sysfs.c ../lib/libsession/beneath.c $(VM_FILES_C) \
    ../lib/libcompat/rw.c ../lib/libdigest/sha256.c ../installer/vm.h \
    ../installer/install.h ../installer/ct.h ../installer/sv.h
$(B)/test_vm_ns: private CFLAGS += -D_GNU_SOURCE $(UBSAN)

# The keys.wrap boot-crypto core, against libkeys (OpenBSD crypto).
$(B)/test_keys: $(LIBKEYS)
$(B)/test_keys: private CFLAGS += -D_GNU_SOURCE

# The layouts a password is read in: the table, the installer's answers
# and kbd's console maps (lib/libkeys/keys_layout.h).
$(B)/test_keys_layout: ../lib/libkeys/keys_layout.c ../installer/answer.c \
    ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c \
    ../lib/libsession/points_hour.c ../lib/libkeys/keys_layout.h \
    ../lib/libkeys/keys_layout_tab.h ../installer/install.h
$(B)/test_keys_layout: private CFLAGS += -D_GNU_SOURCE

$(B)/test_keys_place: $(LIBKEYS)
$(B)/test_keys_place: private CFLAGS += -D_GNU_SOURCE

$(B)/test_bus_msg: $(LIBBUS) $(LIBCOMPAT)

# The compositors' wlroots log sink, against the host's wlroots.
WLR_PC = $(call once,WLR_PC,pkg-config --cflags wlroots-0.20 2>/dev/null)
WLR_CFLAGS = $(WLR_PC) -D_GNU_SOURCE -DWLR_USE_UNSTABLE
WLR_LIBS = $(call once,WLR_LIBS,pkg-config --libs wlroots-0.20 2>/dev/null)
# The screen itself, run on this box's render node as dom0 drives it;
# GBM for its dma-buf source.
$(B)/test_screen: $(LIBBUS) $(LIBCOMPAT) $(BUILDDIR)/bin/scrotwmd/swm-screen
$(B)/test_screen: private CFLAGS += -D_GNU_SOURCE $$(pkg-config --cflags gbm)
$(B)/test_screen: private LDLIBS += $$(pkg-config --libs gbm)

# The screen's scene executor on wlroots' pixman renderer.
$(B)/test_screen_draw: ../bin/scrotwmd/screen_draw.c $(LIBBUS) \
    ../bin/scrotwmd/screen_draw.h
$(B)/test_screen_draw: private CFLAGS += $(WLR_CFLAGS)
$(B)/test_screen_draw: private LDLIBS += $(WLR_LIBS) $$(pkg-config --libs \
    wayland-server pixman-1)

# The desktop tree walked into SCENE , against wlroots'
# own scene on a headless output, drawn by the screen's executor.
$(B)/test_wl_scene: ../bin/swm-wl/wl_scene.c ../bin/scrotwmd/screen_draw.c \
    $(LIBBUS) ../bin/swm-wl/wl_scene.h ../bin/scrotwmd/screen_draw.h
$(B)/test_wl_scene: private CFLAGS += $(WLR_CFLAGS)
$(B)/test_wl_scene: private LDLIBS += $(WLR_LIBS) $$(pkg-config --libs \
    wayland-server pixman-1 libdrm) -lm

# dom0's link to the screen VM: wl_screen.c with
# its frame state (wl_fbuf.c, wl_fchan.c), a fake screen, a fake
# vmm-gfx and a fake output; the frames on this box's i915 render node.
$(B)/test_wl_screen: ../bin/swm-wl/wl_screen.c ../bin/swm-wl/wl_scene.c \
    ../bin/swm-wl/wl_import.c ../bin/swm-wl/wl_fbuf.c \
    ../bin/swm-wl/wl_fchan.c ../bin/swm-wl/wl_log.c \
    ../bin/swm-wl/wl_dmabuf.c ../lib/libsession/net_rec.c \
    ../lib/libsession/session_rw.c $(LIBBUS) $(LIBCOMPAT) \
    ../bin/swm-wl/wl_screen.h ../bin/swm-wl/wl_scene.h \
    ../bin/swm-wl/wl_import.h ../bin/swm-wl/wl_fbuf.h \
    ../bin/swm-wl/wl_fchan.h ../bin/swm-wl/wl_dmabuf.h ../vmm/vgpu_frame.h
$(B)/test_wl_screen: private CFLAGS += $(WLR_CFLAGS) $$(pkg-config --cflags \
    libdrm)
$(B)/test_wl_screen: private LDLIBS += $(WLR_LIBS) $$(pkg-config --libs \
    wayland-server pixman-1 libdrm) -lm

$(B)/test_wl_log: ../bin/swm-wl/wl_log.c ../bin/swm-wl/wl_log.h
$(B)/test_wl_log: private CFLAGS += $(WLR_CFLAGS)
$(B)/test_wl_log: private LDLIBS += $(WLR_LIBS)

$(B)/test_bus_conn: $(LIBBUS) $(LIBCOMPAT)

$(B)/test_session: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_session.c -L$(BUILDDIR)/lib/libsession -L$(BUILDDIR)/lib/libtt -lmonitor -ltt -lsession $(LIBKEYS) $(LIBBUS) $(COMPAT)
$(B)/test_session: test_session.c fail_on.h $(B)/ignore_term $(B)/vmjail_probe $(B)/gfxjail_probe $(LIBMONITOR) $(LIBTT) $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) $(LIBBUS) $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/test_driver: $(LIBSESSION) $(LIBBUS) $(LIBCOMPAT) $(B)/ignore_term

# Links libkeys too: privsep_screen_verify pulls in the monitor (privsep.o),
# which holds the world master through libkeys; and libbus: a WIFI reply's
# check (privsep_async_wifi) validates its join.
$(B)/test_helper_wire: $(LIBMONITOR) $(LIBTT) $(LIBSESSION) $(LIBKEYS) $(LIBBUS) $(LIBCOMPAT)
$(B)/test_helper_wire: private CFLAGS += -DSWMTOOL_TEST='"$(abspath \
    $(B))/swmtool-test"' -DSWMTOOL_NOKEY='"$(abspath $(B))/swmtool-nokey"'

# net_dhcp.c built in (SWM_DOM0_DHCP; the host libsession has the stubs):
# net_agent_wired reads each link's carrier (net_dhcp_carrier).
$(B)/test_net_tap: ../lib/libsession/net_dhcp.c $(LIBSESSION) $(LIBBUS) \
    $(LIBCOMPAT) ../lib/libsession/net_dhcp.h net_tags.h
$(B)/test_net_tap: private CFLAGS += -DSWM_DOM0_DHCP

$(B)/test_net_dns: $(LIBSESSION) $(LIBCOMPAT)

# net_time.c linked in, not from the library, so --wrap reaches the
# calls a row makes fail.
TIME_WRAP = -Wl,--wrap=mkdirat,--wrap=fstat,--wrap=read,--wrap=fchmod,--wrap=write,--wrap=fsync
$(B)/test_net_time: ../lib/libsession/net_time.c \
    ../lib/libsession/beneath.c ../lib/libsession/net_time.h
$(B)/test_net_time: private CFLAGS += $(UBSAN)
$(B)/test_net_time: private LDFLAGS += $(TIME_WRAP)

# The appliance's swap: its header and its partition, no root.
$(B)/test_swap_part: ../lib/libsession/swap_part.c \
    ../lib/libsession/sysfs.c ../lib/libsession/beneath.c \
    ../lib/libsession/swap_part.h ../lib/libsession/sysfs.h
$(B)/test_swap_part: private CFLAGS += $(UBSAN)

$(B)/test_net_nat: $(LIBSESSION) $(LIBCOMPAT)
# nl_talk wrapped: a batch's bytes read back with no root (test_net_nat.c).
$(B)/test_net_nat: private LDLIBS += -Wl,--wrap=nl_talk

$(B)/test_net_router: $(RO)/e2e.o net_world.c $(LIBSESSION) $(LIBCOMPAT) \
    net_world.h

# The dataplane isolation test (root): net_nat's ruleset in packets.
$(B)/test_net_isolation: $(RO)/e2e.o net_world.c $(LIBSESSION) $(LIBCOMPAT) \
    net_world.h

# A byol container's veth, NAT and reach (root), as the monitor makes them.
$(B)/test_byol_ctr_net: $(RO)/e2e.o $(LIBSESSION) $(LIBCOMPAT) net_world.h

$(B)/test_e2elib: $(RO)/e2e.o $(LIBSESSION) $(LIBCOMPAT) vmsw_re.h

# The switch core built in from source, as its one caller (the VMM)
# will build it, trapping on undefined behavior: aarch64 divides by zero
# quietly, and x86_64, where the switch runs, does not.
$(B)/test_net_switch: ../lib/libsession/net_switch.c \
    ../lib/libsession/net_rec.c fail_on.h ../lib/libsession/net_switch.h \
    ../lib/libsession/privsep.h
$(B)/test_net_switch: private CFLAGS += $(UBSAN)

# The trunk's book against a socketpair trunk end, trapping on undefined
# behavior as the switch core's test does.
$(B)/test_net_trunk: ../lib/libsession/net_trunk.c $(LIBSESSION) $(LIBBUS) \
    $(LIBCOMPAT) ../lib/libsession/net_trunk.h ../lib/libsession/net_switch.h \
    net_tags.h
$(B)/test_net_trunk: private CFLAGS += $(UBSAN)

# The sync channel's records and the relay's rules, as the monitor
# and the compositor take them.
$(B)/test_mon_sync: $(LIBSESSION) $(LIBBUS) $(LIBCOMPAT) \
    ../lib/libsession/mon_sync.h ../lib/libsession/net_relay.h net_tags.h
$(B)/test_mon_sync: private CFLAGS += $(UBSAN)

# The async channel: its pair, its record, the monitor's drop and count,
# the compositor's read.
# A VM's vmm-gfx: its start, its end pipe, its reap and its alert, on a
# fake launch.
$(B)/test_mon_log: ../lib/libsession/mon_log.c $(LIBCOMPAT) \
    ../lib/libsession/mon_log.h
$(B)/test_mon_log: private CFLAGS += $(UBSAN)

# The dom0's one Wi-Fi choice: the world's list against a scan.
$(B)/test_mon_wifi: ../lib/libsession/mon_wifi.c ../lib/libsession/mon_wifi.h \
    $(LIBKEYS) $(LIBBUS) $(LIBCOMPAT)
$(B)/test_mon_wifi: private CFLAGS += $(UBSAN)

# F2's GPU: fdinfo, the owner by cgroup, the PMU and /proc on fakes.
$(B)/test_gpu_top: ../lib/libsession/gpu_top.c ../lib/libsession/gpu_top.h \
    ../lib/libsession/helper.h $(LIBCOMPAT)
$(B)/test_gpu_top: private CFLAGS += $(UBSAN)

# The net VM's words with its supplicant: a scan read, a choice said.
$(B)/test_net_wifi: ../lib/libsession/net_wifi.c ../lib/libsession/net_wifi.h \
    $(LIBBUS) $(LIBCOMPAT)
$(B)/test_net_wifi: private CFLAGS += $(UBSAN)

# The TPM's commands, freestanding, as the stub and swmtool build them.
$(B)/test_tpm2: ../lib/libtpm/tpm2.c ../lib/libdigest/sha256.c \
    ../lib/libtpm/tpm2.h ../lib/libdigest/sha256.h $(RO)/uECC.o $(LIBKEYS)
$(B)/test_tpm2: private CFLAGS += -D_GNU_SOURCE $(UBSAN)

# test_boot's unseal in the guest, static: the guest has no lib/libtpm.
$(B)/tpm_unseal: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE -static \
    -o $@ tpm_unseal.c ../lib/libtpm/tpm2.c ../lib/libdigest/sha256.c \
    $(RO)/uECC.o $(LIBKEYS)
$(B)/tpm_unseal: tpm_unseal.c ../lib/libtpm/tpm2.c ../lib/libdigest/sha256.c \
    ../lib/libtpm/tpm2.h ../lib/libdigest/sha256.h $(RO)/uECC.o $(LIBKEYS) \
    $(MKDEPS) | $(B)
	$(cmd_cc)
# libtpm's P-256 (lib/libtpm/libtpm.mk).
$(RO)/uECC.o: private cmd_cc = $(CC) $(TREE_BASE) $(UECC_CFLAGS) -MMD -MP \
    -c -o $@ $<
$(RO)/uECC.o: $(UECC_SRC) $(MKDEPS) | $(RO)
	$(cmd_cc)

# The trunk's firmware archive: a tree's files as the stub lays them.
$(B)/test_mon_netfw: ../lib/libsession/mon_netfw.c ../lib/libdigest/sha256.c \
    ../lib/libsession/mon_netfw.h $(LIBKEYS) $(LIBCOMPAT)
$(B)/test_mon_netfw: private CFLAGS += $(UBSAN)

$(B)/test_qz: ../lib/libsession/qz.c ../lib/libsession/qz.h
$(B)/test_qz: private CFLAGS += $(UBSAN)

$(B)/test_mon_tm: ../lib/libsession/mon_tm.c $(MON_POINTS_SRCS) \
    ../lib/libsession/dmcrypt.c ../lib/libsession/sysfs.c \
    ../lib/libsession/beneath.c $(LIBKEYS) $(LIBCOMPAT) \
    ../lib/libsession/mon_tm.h
$(B)/test_mon_tm: private CFLAGS += $(UBSAN)

$(B)/test_mon_points: $(MON_POINTS_SRCS) \
    ../lib/libsession/dmcrypt.c ../lib/libsession/beneath.c $(LIBCOMPAT) \
    ../lib/libsession/mon_points.h
$(B)/test_mon_points: private CFLAGS += $(UBSAN)

# ttvm's place work, on the host (lib/libtt/place.c).
$(B)/test_backup_place: ../lib/libtt/place.c \
    $(MON_POINTS_SRCS) ../lib/libsession/dmcrypt.c \
    ../lib/libsession/beneath.c $(LIBCOMPAT) ../lib/libtt/place.h \
    ../vmm/backup_wire.h ../lib/libsession/mon_points.h \
    ../lib/libsession/beneath.h
$(B)/test_backup_place: private CFLAGS += -D_GNU_SOURCE $(UBSAN)

# ttvm's wire parsed at both ends, on the host: the agent's
# command loop (lib/libtt/serve.c) and dom0's (backup_vm.c).
$(B)/test_backup_wire: ../lib/libtt/serve.c ../lib/libtt/place.c \
    $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) ../lib/libtt/serve.h \
    ../lib/libtt/place.h ../vmm/backup_wire.h
$(B)/test_backup_wire: private CFLAGS += -D_GNU_SOURCE -pthread

# ttvm booted (make check-backup-vm): dom0's end of its bus.
$(B)/test_backup_vm: $(RO)/e2e.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) \
    ../vmm/backup_wire.h
$(B)/test_backup_vm: private CFLAGS += -D_GNU_SOURCE

# swmtool place list and open on ttvm (make check-backup-vm).
$(B)/test_place_tool: netplace.c place_fixture.c $(RO)/e2e.o $(LIBSESSION) \
    $(LIBKEYS) $(LIBCOMPAT) netplace.h place_fixture.h
$(B)/test_place_tool: private CFLAGS += -D_GNU_SOURCE

# libtt's homes kept apart, through its API, a fake host (make test).
$(B)/test_libtt: libtt_host.c mem_holds.c $(LIBTT) $(LIBSESSION) $(LIBKEYS) \
    $(LIBCOMPAT) libtt_host.h mem_holds.h ../lib/libtt/tt.h
$(B)/test_libtt: private CFLAGS += -D_GNU_SOURCE

# Two homes' real points on a loop XFS, each mounted in its session's
# namespace (check-root).
$(B)/test_libtt_root: libtt_host.c $(RO)/e2e.o $(LIBTT) $(LIBSESSION) $(LIBKEYS) \
    $(LIBCOMPAT) libtt_host.h ../lib/libtt/tt.h
$(B)/test_libtt_root: private CFLAGS += -D_GNU_SOURCE

# The copy child against an agent of the test's own (make test).
$(B)/test_mon_place_wire: ../lib/libtt/place.c $(LIBSESSION) \
    $(LIBKEYS) $(LIBCOMPAT) ../lib/libtt/place.h
$(B)/test_mon_place_wire: private CFLAGS += -D_GNU_SOURCE

# Time travel over months on a clock of its own (make check-months).
$(B)/test_months: ../lib/libdigest/sha256.c $(RO)/e2e.o $(LIBSESSION) \
    $(LIBKEYS) $(LIBCOMPAT)
$(B)/test_months: private CFLAGS += -D_GNU_SOURCE

# byol's place on the network place's NFS export (test_ttd.sh nfs).
$(B)/netplace_run: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) \
    -o $@ netplace_run.c netplace.c $(RO)/e2e.o $(LIBSESSION) $(LIBKEYS) \
    $(LIBCOMPAT)
$(B)/netplace_run: netplace_run.c netplace.c netplace.h $(RO)/e2e.o \
    $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# The copy child's work on ttvm (make check-backup-vm).
$(B)/test_mon_place: netplace.c $(RO)/e2e.o $(LIBSESSION) $(LIBKEYS) \
    $(LIBCOMPAT) netplace.h
$(B)/test_mon_place: private CFLAGS += -D_GNU_SOURCE

$(B)/test_mon_gfx: $(LIBMONITOR) $(LIBTT) $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) \
    ../lib/libsession/mon_gfx.h
$(B)/test_mon_gfx: private CFLAGS += $(UBSAN)

$(B)/test_dom0_floor: $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) \
    ../lib/libsession/session.h

$(B)/test_mon_screen: $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) \
    ../lib/libsession/mon_screen.h
$(B)/test_mon_screen: private CFLAGS += $(UBSAN)

$(B)/test_mon_gfxvm: $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) \
    ../lib/libsession/mon_gfxvm.h ../vmm/vgpu_trunk.h
$(B)/test_mon_gfxvm: private CFLAGS += $(UBSAN)

$(B)/test_mon_async: $(LIBSESSION) $(LIBCOMPAT) fail_on.h \
    ../lib/libsession/mon_async.h ../lib/libsession/alert.h
$(B)/test_mon_async: private CFLAGS += $(UBSAN)

# The dom0 DHCP client, built in: net_dhcp.c with SWM_DOM0_DHCP (the host
# libsession has the stubs), net_tap and seccomp from libsession.
$(B)/test_net_dhcp: ../lib/libsession/net_dhcp.c $(LIBSESSION) $(LIBCOMPAT) \
    ../lib/libsession/net_dhcp.h
$(B)/test_net_dhcp: private CFLAGS += -DSWM_DOM0_DHCP
# The links, the engine's own link and the monitor's clock, for
# net_dhcp_moved's rows (test_net_dhcp.c says which).
$(B)/test_net_dhcp: private LDLIBS += \
    -Wl,--wrap=net_if_cands,--wrap=net_if_up_nov6,--wrap=nl_link_get,--wrap=clock_gettime

$(B)/test_dmcrypt: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_dmcrypt.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)
$(B)/test_dmcrypt: test_dmcrypt.c $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# libsession (mon_points): a home's point on a loop XFS (root).
$(B)/test_points_root: $(RO)/e2e.o $(LIBSESSION) $(LIBCOMPAT)

# LUKS2 interop probe: opens a cryptsetup-formatted image the dom0 way (ioctl-
# only, at the pinned offset with the volume key); test_luks_interop's.
$(B)/dmcrypt_luks_probe: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ dmcrypt_luks_probe.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)
$(B)/dmcrypt_luks_probe: dmcrypt_luks_probe.c $(LIBSESSION) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# Derives keys_data_key(master, id) to a keyfile -- the production layer-2 key
# the installer feeds cryptsetup --volume-key-file and the compositor derives at
# launch; test_luks_interop's, to prove the whole chain.
$(B)/keys_data_key_file: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ keys_data_key_file.c $(LIBKEYS)
$(B)/keys_data_key_file: keys_data_key_file.c $(LIBKEYS) $(MKDEPS) | $(B)
	$(cmd_cc)

# Recovers a test stick's swmdata disk key the stub's way (read-boot-log.sh).
$(B)/keys_open_disk: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) $(TA_MAP) -o $@ keys_open_disk.c $(MON_POINTS_SRCS) ../lib/libsession/dmcrypt.c ../lib/libsession/beneath.c $(LIBKEYS) $(COMPAT)
$(B)/keys_open_disk: keys_open_disk.c $(MON_POINTS_SRCS) ../lib/libsession/mon_points.h ../lib/libsession/dmcrypt.c ../lib/libsession/beneath.c $(LIBKEYS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)
	@$(call keep_cmd,$(cmd_cc))

# Counts the boot handoff's secrets in a qemu dump of guest RAM (the host
# boot test and verify-appliance-usb.sh).
# check-handoff's own programs (the top Makefile's nested builds): L1's
# /init, static, as L1's initramfs has no library to load; L2's /init,
# l2_idle, static, the top Makefile's nest-l2 makes into L2's initramfs,
# never nested-handoff's, made while nest-l2 runs; mkrom
# makes the bochs-display's ROM on L0.  handoff_drive has gpu.c built
# again with the test rows (GPU_TEST_ROWS), linked ahead of
# libsession's own.
NB = $(B)/nested
NESTED_LIBS = $(LIBMONITOR) $(LIBTT) $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT)
$(NB):
	mkdir -p $@
$(NB)/l2_idle: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ l2_idle.c
$(NB)/l2_idle: l2_idle.c $(MKDEPS) | $(NB)
	$(cmd_cc)
$(NB)/vmsw_l1: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ vmsw_l1.c
$(NB)/vmsw_l1: vmsw_l1.c $(MKDEPS) | $(NB)
	$(cmd_cc)
$(NB)/handoff_drive: private cmd_cc = $(CC) $(CFLAGS) -DGPU_TEST_ROWS -DSWM_TEST_BUILD $(LDFLAGS) \
	    -static -o $@ handoff_drive.c ../lib/libsession/gpu.c \
	    $(NESTED_LIBS)
$(NB)/handoff_drive: handoff_drive.c ../lib/libsession/gpu.c $(NESTED_LIBS) \
    $(MKDEPS) | $(NB)
	$(cmd_cc)
$(NB)/mkrom: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ mkrom.c
$(NB)/mkrom: mkrom.c $(MKDEPS) | $(NB)
	$(cmd_cc)
nested-handoff: $(NB)/handoff_drive $(NB)/mkrom

$(B)/handoff_scan: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ handoff_scan.c $(LIBKEYS)
$(B)/handoff_scan: handoff_scan.c $(LIBKEYS) $(MKDEPS) | $(B)
	$(cmd_cc)

# The dom0's path rules (fstab mount points, image labels): libsession.
$(B)/test_dom0_paths: $(LIBSESSION) $(LIBCOMPAT) \
    ../lib/libsession/session.h ../lib/libsession/dom0_fstab.h

# The monitor's held-master module: links libsession + libkeys.
$(B)/test_monitor_keys: $(LIBMONITOR) $(LIBTT) $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT)

# The install-time world provisioning, opened the dom0 way: links the
# installer's provision.c (and execute.c, its run_cmd) with libkeys +
# libsession (dmcrypt).
$(B)/test_provision: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE -DSWMTOOL_TEST='"$(abspath $(B))/swmtool-test"' $(LDFLAGS) -o $@ test_provision.c $(RO)/tally.o ../installer/provision.c ../installer/execute.c -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)
$(B)/test_provision: test_provision.c $(RO)/tally.o ../installer/provision.c ../installer/execute.c ../installer/install.h ../installer/provision.h ../lib/libkeys/keys.h ../lib/libsession/session.h kernels_fixture.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) $(MKDEPS) | $(B) swmtool-test
	$(cmd_cc)

# The appliance lay-down: appliance.c over provision, the answer parser, the
# plan and the disk gates, built with the TEST release key (as the swmtool
# its root half runs is: swmtool-test, below); the release directory it
# makes is signed with that key by mkkeys -r.
include ../lib/libkeys/release.mk
# The TEST kernel key (release.mk's TEST_KERNEL_PUB, TEST_KERNEL_PK):
# swmtool-test's and these tests', which lay the kernels
# kernels_fixture.h makes and signs with it.
TA_RELEASE_PK := $(call signify_pk,$(TEST_KEYS)/test-release.pub)
APPLIANCE_KEY = -DAPPLIANCE_RELEASE_PK='$(call pk_c,$(TA_RELEASE_PK))' \
	-DAPPLIANCE_KERNEL_PK='$(call pk_c,$(TEST_KERNEL_PK),0)'
# kernels.c's verifier and zstd, as swmtool links them: the vendored
# signify objects swmtool-test built, libzstd static.
APPLIANCE_SIG = ../lib/libsignify/verify.c \
	$(addprefix $(BUILDDIR)/installer/obj/sig_, crypto_api.o fe25519.o \
	sc25519.o mod_ge25519.o mod_ed25519.o sha512.o) \
	-Wl,-Bstatic -lzstd -Wl,-Bdynamic
APPLIANCE_TEST_KEY = $(APPLIANCE_KEY) -DAPPLIANCE_RELEASE_PK_IS_TEST
APPLIANCE_SRCS = ../installer/appliance.c ../installer/fill.c ../installer/vm_deps.c ../installer/kernels.c ../installer/upgrade.c ../lib/libtt/restore.c ../lib/libtt/child.c ../lib/libtt/agent.c ../lib/libtt/serve.c ../lib/libtt/place.c ../installer/provision.c ../installer/execute.c ../installer/answer.c ../installer/plan.c ../installer/plan_gen.c ../installer/disk.c ../installer/tpm.c ../lib/libtpm/tpm2.c ../lib/libdigest/sha256.c ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c
$(B)/test_appliance: private cmd_cc = $(CC) $(CFLAGS) $(TA_LEG_NAMES) $(APPLIANCE_TEST_KEY) -DREGRESS_DIR=\"$(CURDIR)\" -D_GNU_SOURCE $(LDFLAGS) $(TA_MAP) -o $@ test_appliance.c mem_holds.c place_fixture.c $(RO)/tally.o $(RO)/e2e.o $(RO)/uECC.o $(APPLIANCE_SRCS) $(APPLIANCE_SIG) -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT) -lcrypt
$(B)/test_appliance: test_appliance.c mem_holds.c place_fixture.c $(RO)/tally.o $(RO)/e2e.o $(RO)/uECC.o $(APPLIANCE_SRCS) ../installer/appliance.h ../installer/install.h ../installer/ct.h ../installer/sv.h ../installer/vm.h ../installer/provision.h kernels_fixture.h mem_holds.h place_fixture.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) $(MKDEPS) | $(B) $(B)/mkkeys $(B)/conf_check $(B)/xbps_standin $(B)/keys_open_disk swmtool-test swmtool-nokey
	$(cmd_cc)
	@$(call keep_cmd,$(cmd_cc))

# test_prompts' prompt, asked as swmtool asks it (plan_gen.c).
$(B)/prompt_drive: private cmd_cc = $(CC) $(CFLAGS) $(APPLIANCE_TEST_KEY) -D_GNU_SOURCE $(LDFLAGS) -o $@ prompt_drive.c $(APPLIANCE_SRCS) $(APPLIANCE_SIG) -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT) -lcrypt
$(B)/prompt_drive: prompt_drive.c $(APPLIANCE_SRCS) ../installer/appliance.h ../installer/install.h ../installer/ct.h ../installer/sv.h ../installer/vm.h ../installer/provision.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/test_firmware: ../installer/firmware.c ../lib/libsession/beneath.c \
    ../installer/execute.c $(LIBKEYS) \
    $(LIBCOMPAT) ../installer/firmware.h ../installer/install.h
$(B)/test_firmware: private CFLAGS += -D_GNU_SOURCE

# The root's own xbps-install for swmtool add's legs: static, as a test
# world root has no libc of its own.
$(B)/xbps_standin: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ xbps_standin.c
$(B)/xbps_standin: xbps_standin.c $(MKDEPS) | $(B)
	$(cmd_cc)
	@$(call keep_cmd,$(cmd_cc))

# test_vm_boot.sh's guest's /init, static: its archive has no libc.
$(B)/vm_guest_init: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ \
		vm_guest_init.c
$(B)/vm_guest_init: vm_guest_init.c $(MKDEPS) | $(B)
	$(cmd_cc)

# test_vm_boot.sh's console peer: the relay's read to EOF after a hang up.
$(B)/vm_con_drain: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ vm_con_drain.c
$(B)/vm_con_drain: vm_con_drain.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The same file built with the TEST key's value and without its flag, as a
# release swmtool is: the slot configs a release lays down (no verifier
# probes, and they still parse), and no leg past them.
$(B)/test_appliance_release: private cmd_cc = $(CC) $(CFLAGS) $(TA_LEG_NAMES) $(APPLIANCE_KEY) -DREGRESS_DIR=\"$(CURDIR)\" -D_GNU_SOURCE $(LDFLAGS) -o $@ test_appliance.c mem_holds.c place_fixture.c $(RO)/tally.o $(RO)/e2e.o $(RO)/uECC.o $(APPLIANCE_SRCS) $(APPLIANCE_SIG) -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT) -lcrypt
$(B)/test_appliance_release: test_appliance.c mem_holds.c place_fixture.c $(RO)/tally.o $(RO)/e2e.o $(RO)/uECC.o $(APPLIANCE_SRCS) ../installer/appliance.h ../installer/install.h ../installer/provision.h kernels_fixture.h mem_holds.h place_fixture.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) $(MKDEPS) | $(B) $(B)/mkkeys $(B)/conf_check swmtool-test
	$(cmd_cc)

# Helpers for the dom0 DHCP wire test (test_net_dhcp_wire, root): the
# monitor side built in (SWM_DOM0_DHCP), and a scripted server.
$(B)/net_dhcp_run: private cmd_cc = $(CC) $(CFLAGS) -DSWM_DOM0_DHCP $(LDFLAGS) -o $@ net_dhcp_run.c ../lib/libsession/net_dhcp.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)
$(B)/net_dhcp_run: net_dhcp_run.c ../lib/libsession/net_dhcp.c ../lib/libsession/net_dhcp.h $(LIBSESSION) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# A VM's tap with its fd held open, as qemu's (test_byol_lan0).
$(B)/tap_hold: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ tap_hold.c
$(B)/tap_hold: tap_hold.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The session NAT's ruleset for a test's ports, or its table gone, a flush
# with no nft (test_byol_vmnat, root).
$(B)/nat_ensure: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ nat_ensure.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)
$(B)/nat_ensure: nat_ensure.c ../lib/libsession/net_nat.h ../lib/libsession/net_nl.h $(LIBSESSION) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# A running qemu's VGA text screen, by QMP (test_vmnat_live, root).
$(B)/vga_text: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ vga_text.c
$(B)/vga_text: vga_text.c $(MKDEPS) | $(B)
	$(cmd_cc)

# test_vm_image's seed reader, no mount (no mtools on the host), and its
# bcrypt check; test_vm_image_void's bcrypt hashes.
$(B)/vm_seed: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ vm_seed.c -lcrypt
$(B)/vm_seed: vm_seed.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The ACPI power button over QMP, as swmtool vm stop presses it
# (vm-image-void-live).
$(B)/qmp: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ ../scripts/appliance/qmp.c
$(B)/qmp: ../scripts/appliance/qmp.c $(MKDEPS) | $(B)
	$(cmd_cc)

# test_byol_hook's hook: byol's kernel hook as swmtool update writes it.
$(B)/byol_hook: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) \
	-o $@ $(filter %.c,$^)
$(B)/byol_hook: byol_hook.c ../installer/plan.c ../installer/answer.c \
    ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c \
    ../lib/libsession/points_hour.c \
    ../lib/libkeys/keys_layout.c \
    ../installer/install.h ../installer/appliance.h ../installer/provision.h \
    ../lib/libkeys/keys.h ../lib/libsession/session.h \
    ../lib/libsession/session_uid.h ../lib/libsession/gpu_rom.h \
    ../lib/libcompat/rw.h ../lib/libswm/conflex.h \
    ../lib/libcompat/fparseln.h $(MKDEPS) | $(B)
	$(cmd_cc)

# test_byol_totp's phone: the TOTP code of a base32 secret, now.
$(B)/totp_code: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ \
	totp_code.c $(LIBKEYS)
$(B)/totp_code: totp_code.c ../lib/libkeys/keys.h $(LIBKEYS) $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/dhcp_serve: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ dhcp_serve.c
$(B)/dhcp_serve: dhcp_serve.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The dom0 DHCP wire test (root): the two helpers above on a veth.  Named
# apart from test_net_dhcp, the parse and lease check (no root).
$(B)/test_net_dhcp_wire: $(RO)/e2e.o $(LIBSESSION) $(LIBCOMPAT)

# The DHCP link edge on a wire, in C (root): the engine told the link
# came up again, dhcp_serve its server; the monitor side built in, as
# test_net_dhcp.  CLOCK_BOOTTIME wrapped: the engine reads it near boot,
# as in the net VM.  NET_DHCP_TRACE: the engine says in each packet what
# it decided it on.
$(B)/test_dhcp_link: private cmd_cc = $(CC) $(CFLAGS) -DSWM_DOM0_DHCP -DNET_DHCP_TRACE $(LDFLAGS) -Wl,--wrap=clock_gettime -o $@ test_dhcp_link.c e2e.c ../lib/libsession/net_dhcp.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)
$(B)/test_dhcp_link: test_dhcp_link.c e2e.c e2e.h ../lib/libsession/net_dhcp.c ../lib/libsession/net_dhcp.h $(LIBSESSION) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# swm-ntp's own code, against swm-ntp's objects; the kernel's calls
# stubbed by --wrap (test_swm_ntp.c says which).  The objects are
# swm-ntp's own make, as an archive is its library's: made on a tree
# that never made swm-ntp, and again as its sources are now.  Its make
# writes an object only when it is out of date.
NTP_OBJ = $(BUILDDIR)/bin/swm-ntp
NTP_OBJS = $(NTP_OBJ)/swm_ntp.o $(NTP_OBJ)/compat.o $(NTP_OBJ)/pledge.o \
	$(NTP_OBJ)/v_config.o $(NTP_OBJ)/v_log.o $(NTP_OBJ)/v_imsg.o \
	$(NTP_OBJ)/v_imsg-buffer.o
$(NTP_OBJS) &: FORCE
	@$(MAKE) -s --no-print-directory -C ../bin/swm-ntp \
	    BUILDDIR=$(BUILDDIR) $(NTP_OBJS)
NTP_CFLAGS = -D_GNU_SOURCE -I../bin/swm-ntp -I../bin/swm-ntp/compat -I../bin/swm-ntp/VENDOR \
	-include ../bin/swm-ntp/compat/compat.h
NTP_WRAP = -Wl,--wrap=ioctl,--wrap=open,--wrap=adjtimex,--wrap=clock_gettime \
	-Wl,--wrap=gettimeofday,--wrap=readlink,--wrap=pipe2,--wrap=calloc,--wrap=strdup \
	-Wl,--wrap=session_caps_drop_phase2
$(B)/test_swm_ntp: $(NTP_OBJS) $(LIBSESSION) $(LIBCOMPAT)
$(B)/test_swm_ntp: private CFLAGS += $(NTP_CFLAGS)
$(B)/test_swm_ntp: private LDFLAGS += $(NTP_WRAP)

# The time server past the net VM's uplink: its clock and an offset.
$(B)/ntp_serve: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ ntp_serve.c
$(B)/ntp_serve: ntp_serve.c $(MKDEPS) | $(B)
	$(cmd_cc)

# swm-ntp started as the net VM's PID 1 starts it (test_swm_ntp_live.sh).
$(B)/ntp_launch: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ ntp_launch.c \
		-L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)
$(B)/ntp_launch: ntp_launch.c $(LIBSESSION) $(MKDEPS) | $(B)
	$(cmd_cc)

# A host past the net VM's uplink for test_vm_switch: bytes to count.
$(B)/dns_serve: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ dns_serve.c
$(B)/dns_serve: dns_serve.c $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/bulk_serve: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ bulk_serve.c
$(B)/bulk_serve: bulk_serve.c $(MKDEPS) | $(B)
	$(cmd_cc)

# A template's own end clears its mark, as root.
$(B)/test_template_end: $(RO)/e2e.o $(LIBSESSION) $(LIBCOMPAT)

# The switch, live, end to end, as root.
$(B)/test_vm_switch: $(RO)/e2e.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) vmsw_re.h

$(B)/test_shm_alloc: $(LIBCOMPAT)

# A VM's frames on its GPU device: guest_kms.c on a fake libdrm, whose
# headers it needs and whose library it does not link.
DRM_CFLAGS != pkg-config --cflags libdrm 2>/dev/null || echo
$(B)/test_gkms: ../bin/scrotwmd/guest_kms.c ../bin/scrotwmd/guest_kms.h
$(B)/test_gkms: private CFLAGS += $(DRM_CFLAGS)

# The held chain's timer is 1 second here, not 10: the test waits it out.
# The VMM's filter too: a child installs it as the device leaves it.
$(B)/test_vgpu: vgfx_fake.c ../vmm/virtio_gpu.c $(RO)/virtqueue.o \
    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c \
    ../vmm/seccomp_vmm.c ../lib/libsession/seccomp.c vgfx_fake.h \
    ../vmm/vmm.h ../vmm/pci.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h \
    ../vmm/vgpu_wire.h ../lib/libsession/net_switch.h
$(B)/test_vgpu: private LDFLAGS += -pthread -DVGPU_HOLD_MS=1000

# vmm-gfx's server on a fake virglrenderer (vgfx_virgl.c, and the header
# of its calls in virgl/), with its own seccomp list and the builder.
VGFX_SRCS = test_vgfx.c tally.c vgfx_virgl.c ../bin/vmm-gfx/gfx.c ../lib/libsession/net_rec.c \
	../bin/vmm-gfx/seccomp_gfx.c ../lib/libsession/seccomp.c
VGFX_DEPS = $(VGFX_SRCS) vgfx_virgl.h virgl/virglrenderer.h \
	../bin/vmm-gfx/gfx.h ../vmm/vgpu_wire.h ../vmm/vgpu_frame.h \
	../vmm/virtio_mmio.h ../lib/libsession/seccomp.h
$(B)/test_vgfx: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE -Ivirgl $(LDFLAGS) -pthread -o $@ \
		$(VGFX_SRCS)
$(B)/test_vgfx: $(VGFX_DEPS) $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/test_virtqueue: $(RO)/virtqueue.o ../vmm/vmm.h ../vmm/virtio_mmio.h \
    ../vmm/virtqueue.h

$(B)/test_vcon: ../vmm/virtio_console.c ../vmm/vgfx_trunk.c \
    ../vmm/fuse_srv.c ../lib/libsession/net_switch.c \
    ../lib/libsession/net_rec.c $(RO)/virtqueue.o ../vmm/vmm.h \
    ../vmm/virtio_mmio.h ../vmm/virtqueue.h ../vmm/vgpu_trunk.h \
    ../vmm/fuse_srv.h
$(B)/test_vcon: private LDFLAGS += -pthread

$(B)/test_vblk: ../vmm/virtio_blk.c $(RO)/virtqueue.o two_vcpus.h \
    ../vmm/vmm.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h
$(B)/test_vblk: private LDFLAGS += -pthread

$(B)/test_vballoon: ../vmm/virtio_balloon.c $(RO)/virtqueue.o two_vcpus.h \
    ../vmm/vmm.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h
$(B)/test_vballoon: private LDFLAGS += -pthread

$(B)/test_vnet: ../vmm/virtio_net.c $(RO)/virtqueue.o \
    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c \
    ../vmm/seccomp_vmm.c ../lib/libsession/seccomp.c ../vmm/vmm.h \
    ../vmm/virtio_mmio.h ../vmm/virtqueue.h ../lib/libsession/net_switch.h
$(B)/test_vnet: private LDFLAGS += -pthread

$(B)/test_vgfx_trunk: ../vmm/vgfx_trunk.c ../lib/libsession/net_switch.c \
    ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c \
    ../lib/libsession/seccomp.c ../vmm/vmm.h ../vmm/vgpu_trunk.h \
    ../vmm/vgpu_wire.h ../lib/libsession/net_switch.h

# The GEM leg of the gfx VM's trunk, on fakes, its good path under the
# gfx VM's filter.
$(B)/test_gfxvm_map: ../vmm/vgfx_trunk.c ../lib/libsession/net_switch.c \
    ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c \
    ../lib/libsession/seccomp.c ../vmm/vmm.h ../vmm/vgpu_trunk.h \
    ../vmm/vgpu_frame.h ../vmm/vgpu_wire.h ../lib/libsession/net_switch.h

$(B)/test_gfxvm_agent: ../lib/libsession/gfxvm_agent.c \
    ../lib/libsession/gfxvm_agent.h ../vmm/vgpu_trunk.h

# The gfx VM's jail of a vmm-gfx, run as root by check-root on jail_probe,
# static: the jail's root is empty.
$(B)/test_gfxvm_jail: ../lib/libsession/gfxvm_jail.c \
    ../lib/libsession/session_caps.c ../lib/libsession/sysfs.c \
    ../lib/libsession/beneath.c ../lib/libsession/session_rw.c \
    $(LIBCOMPAT) ../lib/libsession/gfxvm_jail.h
$(B)/test_gfxvm_jail: private CFLAGS += -D_GNU_SOURCE

$(B)/jail_probe: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ jail_probe.c
$(B)/jail_probe: jail_probe.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The gfx VM's /init for check-gfx-fuzz's gfx VM leg (test_gfxvm_fuzz.sh),
# static: alone in an initramfs with the fuzzer, its loader and
# libraries.
$(B)/gfxvm_fuzz: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ gfxvm_fuzz.c
$(B)/gfxvm_fuzz: gfxvm_fuzz.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The gfx VM's /init for check-vm's leg 13 (test_vm_gfxvm.sh), static:
# the shipped agent beside it as /agent, a slot's vmm-gfx killed by its pid.
$(B)/gfxvm_kill: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ gfxvm_kill.c
$(B)/gfxvm_kill: gfxvm_kill.c ../lib/libsession/gfxvm_jail.h tally.h $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/test_vfs_fuse: ../vmm/fuse_srv.c ../vmm/fuse_srv.h

$(B)/test_virtio_fs: ../vmm/virtio_fs.c ../vmm/fuse_srv.c $(RO)/virtqueue.o \
    two_vcpus.h ../vmm/vmm.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h \
    ../vmm/fuse_srv.h
$(B)/test_virtio_fs: private LDFLAGS += -pthread

$(B)/test_vmm_halt: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -pthread -Wl,--wrap=pthread_kill -o $@ \
	    test_vmm_halt.c $(RO)/tally.o \
		../vmm/kvm.c ../vmm/serial.c ../vmm/arch_x86_64.c ../vmm/pci.c ../vmm/acpi.c ../lib/libdigest/sha256.c ../vmm/virtio_console.c ../vmm/vgfx_trunk.c ../vmm/virtio_blk.c ../vmm/virtio_fs.c ../vmm/virtio_balloon.c ../vmm/virtio_gpu.c ../vmm/virtio_net.c ../vmm/fuse_srv.c $(RO)/virtqueue.o \
		../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c \
		../lib/libsession/seccomp.c
$(B)/test_vmm_halt: test_vmm_halt.c $(RO)/tally.o ../vmm/seccomp_vmm.c ../vmm/kvm.c ../vmm/serial.c ../vmm/arch_x86_64.c ../vmm/pci.c ../vmm/acpi.c ../lib/libdigest/sha256.c ../vmm/virtio_console.c ../vmm/vgfx_trunk.c ../vmm/virtio_blk.c ../vmm/virtio_fs.c ../vmm/virtio_balloon.c ../vmm/virtio_gpu.c ../vmm/virtio_net.c ../vmm/fuse_srv.c $(RO)/virtqueue.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/vmm.h ../vmm/pci.h ../lib/libsession/net_switch.h ../lib/libdigest/sha256.h $(MKDEPS) | $(B)
	$(cmd_cc)

# The in-process signify verifier over the real signed index; links the
# vendored crypto in via libsession, so it needs no vmm backend and runs
# wherever the blob is built.  test_kernel.sh drives it.
$(B)/test_signify: $(LIBSESSION) $(LIBCOMPAT)

# What check-kernel needs beyond the libraries; empty where there is no backend.
kvm-tests: $(B)/vm_wire_test $(B)/test_signify $(KVM_TESTS)

$(B)/test_isolation: $(LIBBUS) $(LIBSESSION) $(LIBCOMPAT)

SEAT_CFLAGS != pkg-config --cflags libseat 2>/dev/null || echo
SEAT_LIBS != pkg-config --libs libseat 2>/dev/null || echo -lseat

$(B)/test_seat_live:
$(B)/test_seat_live: private CFLAGS += $(SEAT_CFLAGS)
$(B)/test_seat_live: private LDLIBS += $(SEAT_LIBS)

$(B)/test_resolv: ../kernel/resolv.c ../kernel/resolv.h

$(B)/test_fb_cmdline: ../kernel/fb_cmdline.c \
    ../lib/libsession/session_uid.c ../kernel/fb_cmdline.h \
    ../lib/libbus/bus_msg.h ../lib/libsession/session_uid.h

$(B)/test_count: ../kernel/count.c ../kernel/count.h

$(B)/test_media_done: ../scripts/appliance/media-init
$(B)/test_media_done: private CFLAGS += -D_GNU_SOURCE

$(B)/test_modules: ../kernel/modules.c ../kernel/modules.h

$(B)/test_osrelease: ../kernel/osrelease.c ../kernel/osrelease.h

# The sources many tests link, compiled once (their objects, not each
# test's own copy): the C tally, the e2e library, the virtqueue.
$(RO):
	mkdir -p $@
$(RO)/tally.o: private cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
$(RO)/tally.o: tally.c $(MKDEPS) | $(RO)
	$(cmd_cc)
$(RO)/e2e.o: private cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
$(RO)/e2e.o: e2e.c $(MKDEPS) | $(RO)
	$(cmd_cc)
# The device models under clang's ThreadSanitizer: two vcpus at a register
# block at once (test_two_vcpus) is a race reported if a device's mutex is
# missing, which a plain build of the same test cannot see.  clang, since gcc
# has no libtsan here.
TSAN_CC ?= clang
TS = $(B)/tsan
TSAN_FLAGS = $(CFLAGS) -fsanitize=thread -O1 -pthread
$(TS):
	mkdir -p $@
$(TS)/test_vblk: test_vblk.c tally.c two_vcpus.h ../vmm/virtio_blk.c ../vmm/virtqueue.c ../vmm/vmm.h | $(TS)
	$(TSAN_CC) $(TSAN_FLAGS) -o $@ test_vblk.c tally.c ../vmm/virtio_blk.c ../vmm/virtqueue.c
$(TS)/test_vballoon: test_vballoon.c tally.c two_vcpus.h ../vmm/virtio_balloon.c ../vmm/virtqueue.c ../vmm/vmm.h | $(TS)
	$(TSAN_CC) $(TSAN_FLAGS) -o $@ test_vballoon.c tally.c ../vmm/virtio_balloon.c ../vmm/virtqueue.c
$(TS)/test_virtio_fs: test_virtio_fs.c tally.c two_vcpus.h ../vmm/virtio_fs.c ../vmm/fuse_srv.c ../vmm/virtqueue.c ../vmm/vmm.h | $(TS)
	$(TSAN_CC) $(TSAN_FLAGS) -o $@ test_virtio_fs.c tally.c ../vmm/virtio_fs.c ../vmm/fuse_srv.c ../vmm/virtqueue.c
# The GPU device's 3D path: four vcpu threads, its io thread and the fake
# vmm-gfx on a thread of its own, at once (test_four).
$(TS)/test_vgpu: test_vgpu.c tally.c vgfx_fake.c vgfx_fake.h ../vmm/virtio_gpu.c \
    ../vmm/virtqueue.c ../vmm/vmm.h ../vmm/pci.h ../vmm/vgpu_wire.h \
    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../lib/libsession/net_switch.h | $(TS)
	$(TSAN_CC) $(TSAN_FLAGS) -DVGPU_HOLD_MS=1000 -o $@ test_vgpu.c tally.c \
		vgfx_fake.c ../vmm/virtio_gpu.c ../vmm/virtqueue.c \
		../lib/libsession/net_switch.c ../lib/libsession/net_rec.c

# test_pci's, here for the ThreadSanitizer build too.
PCI_SRCS = test_pci.c ../vmm/pci.c ../vmm/seccomp_vmm.c \
    ../lib/libsession/seccomp.c tally.c
# The PCI bus: four device threads fire vectors and check Bus Master
# Enable while the guest's rewrites the MSI-X table and toggles the
# command register and the control word (test_four).
$(TS)/test_pci: $(PCI_SRCS) ../vmm/pci.h ../vmm/vmm.h | $(TS)
	$(TSAN_CC) $(TSAN_FLAGS) -DPCI_TSAN -o $@ $(PCI_SRCS)

# test_vfio's, here for the ThreadSanitizer build too.
VFIO_SRCS = test_vfio.c ../vmm/vfio.c ../vmm/pci.c ../vmm/kvm.c \
    ../vmm/seccomp_vmm.c ../lib/libsession/seccomp.c \
    ../lib/libsession/vfio_place.c tally.c
# A whole GPU's function (vfio.c, pci.c) on the fake VFIO and KVM: four
# vcpus take BAR exits and config writes while a fifth moves a BAR and
# toggles its decode, and a sixth runs past the budget, whose sleep
# finds no lock held (test_threads).  Its filter test forks a child
# under seccomp, which the sanitizer cannot run in: left out.
$(TS)/test_vfio: $(VFIO_SRCS) ../vmm/vmm.h ../vmm/vmm_exit.h ../vmm/pci.h \
    ../lib/libsession/seccomp.h | $(TS)
	$(TSAN_CC) $(TSAN_FLAGS) -DVFIO_TSAN -o $@ $(VFIO_SRCS)

# vmm-gfx's fence callbacks from eight threads while its main thread
# writes the socket (test_storm); the list as its census build has it,
# logging, as the sanitizer's own calls are not on it.
$(TS)/test_vgfx: $(VGFX_DEPS) | $(TS)
	$(TSAN_CC) $(TSAN_FLAGS) -D_GNU_SOURCE -DSWM_GFX_CENSUS -DSWM_TEST_BUILD -Ivirgl -o $@ \
		$(VGFX_SRCS)

check-tsan:
	@if ! command -v $(TSAN_CC) > /dev/null; then \
		echo "SKIP: check-tsan: no $(TSAN_CC)"; exit 0; fi; \
	$(MAKE) BUILDDIR=$(BUILDDIR) tsan-run

tsan-run: $(TS)/test_vblk $(TS)/test_vballoon $(TS)/test_virtio_fs $(TS)/test_vgpu \
    $(TS)/test_vgfx $(TS)/test_pci $(TS)/test_vfio
	@echo "=== Running the device models under ThreadSanitizer ==="
	@for t in test_vblk test_vballoon test_virtio_fs test_vgpu test_vgfx \
	    test_pci test_vfio; do \
		TSAN_OPTIONS=halt_on_error=1:exitcode=66 $(TS)/$$t > $(TS)/$$t.log 2>&1 || \
		    { tail -40 $(TS)/$$t.log; echo "FAIL: $$t under tsan"; exit 1; }; \
		grep -h 'passed' $(TS)/$$t.log; \
	done

$(RO)/virtqueue.o: private cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
$(RO)/virtqueue.o: ../vmm/virtqueue.c $(MKDEPS) | $(RO)
	$(cmd_cc)
-include $(wildcard $(RO)/*.d)

# The brk heap: the test, the glue, the VMM's real filter and the FUSE
# server with our warnings, over vmm's own dlmalloc object -- the one that
# ships, with its seed and its checks (vmm/Makefile, brk_malloc.h).
# test_vmm_brk_musl.sh builds the same thing static against musl.
BRK_SRCS = test_vmm_brk.c ../vmm/brk_malloc.c ../vmm/seccomp_vmm.c \
    ../lib/libsession/seccomp.c ../vmm/fuse_srv.c \
    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../lib/libsession/seccomp_app.c
VMM_BRK = $(BUILDDIR)/vmm/brk_dlmalloc.o
$(VMM_BRK): vmm-brk
	cd ../vmm && $(MAKE) BUILDDIR=$(BUILDDIR) $@
vmm-brk:

$(B)/test_vmm_brk: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(BRK_SRCS) $(VMM_BRK)
$(B)/test_vmm_brk: $(BRK_SRCS) $(VMM_BRK) ../vmm/brk_malloc.h ../vmm/fuse_srv.h ../vmm/vmm.h ../lib/libsession/seccomp.h ../lib/libsession/net_switch.h $(MKDEPS) | $(B)
	$(cmd_cc)

# The keyboard F2's and F11's asked acts take (bin/swm-wl/wl_gate.h).
$(B)/test_panel_gate: ../bin/swm-wl/wl_gate.h

# F11's screen in every state.
$(B)/test_f11_screen: ../bin/swm-wl/wl_f11.c ../bin/swm-wl/wl_answer.c \
    ../bin/swm-wl/wl_fscreen.c ../lib/libswm/safe_text.c $(LIBSESSION) \
    $(LIBKEYS) $(LIBCOMPAT) ../bin/swm-wl/wl_f11.h ../bin/swm-wl/wl_answer.h \
    ../bin/swm-wl/wl_fscreen.h ../lib/libswm/safe_text.h

# F2's engine opened on GPU_TOP samples.
$(B)/test_f2_engine: ../bin/swm-wl/wl_f2.c ../bin/swm-wl/wl_fscreen.c \
    ../lib/libswm/safe_text.c ../lib/libswm/safe_text.h \
    ../lib/libsession/gpu_top.c $(LIBCOMPAT) ../bin/swm-wl/wl_f2.h \
    ../bin/swm-wl/wl_fscreen.h ../lib/libsession/gpu_top.h \
    ../lib/libsession/helper.h
$(B)/test_f2_engine: private CFLAGS += $(UBSAN)

# Every F screen's keys line, help page and popup, on F2's to F12's; -r
# prints F1 to F10 and F12.
$(B)/test_fscreen: ../bin/swm-wl/wl_fscreen.c ../bin/swm-wl/wl_f1.c \
    ../bin/swm-wl/wl_f2.c ../bin/swm-wl/wl_f3.c ../bin/swm-wl/wl_f4.c \
    ../bin/swm-wl/wl_f5.c ../bin/swm-wl/wl_f6.c ../bin/swm-wl/wl_f7.c \
    ../bin/swm-wl/wl_f8.c ../bin/swm-wl/wl_f9.c ../bin/swm-wl/wl_f10.c \
    ../bin/swm-wl/wl_f11.c ../bin/swm-wl/wl_f12.c ../bin/swm-wl/wl_answer.c \
    ../bin/swm-wl/guru_set.c ../lib/libsession/alert.c \
    ../lib/libswm/safe_text.c ../lib/libsession/gpu_top.c $(LIBSESSION) \
    $(LIBBUS) $(LIBKEYS) $(LIBCOMPAT) ../bin/swm-wl/wl_fscreen.h \
    ../bin/swm-wl/wl_f1.h ../bin/swm-wl/wl_f2.h ../bin/swm-wl/wl_f3.h \
    ../bin/swm-wl/wl_f4.h ../bin/swm-wl/wl_f5.h ../bin/swm-wl/wl_f6.h \
    ../bin/swm-wl/wl_f7.h ../bin/swm-wl/wl_f8.h ../bin/swm-wl/wl_f9.h \
    ../bin/swm-wl/wl_f10.h ../bin/swm-wl/wl_f11.h ../bin/swm-wl/wl_f12.h \
    ../bin/swm-wl/wl_gate.h ../bin/swm-wl/wl_answer.h \
    ../bin/swm-wl/guru_set.h ../lib/libkeys/keys.h ../lib/libsession/alert.h \
    ../lib/libswm/safe_text.h ../lib/libsession/gpu_top.h \
    ../lib/libsession/helper.h
$(B)/test_fscreen: private CFLAGS += $(UBSAN)

# F6: its images on fake block device stat files, its rows and its list.
$(B)/test_f6_io: ../bin/swm-wl/wl_f6.c ../bin/swm-wl/wl_f11.c \
    ../bin/swm-wl/wl_fscreen.c ../lib/libswm/safe_text.c \
    ../bin/swm-wl/wl_answer.c $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) \
    ../bin/swm-wl/wl_f6.h ../bin/swm-wl/wl_fscreen.h ../bin/swm-wl/wl_f11.h \
    ../bin/swm-wl/wl_answer.h

# F7's USB device detail on a fake sysfs.
$(B)/test_f7_detail: ../bin/swm-wl/wl_f7.c ../bin/swm-wl/wl_fscreen.c \
    ../lib/libswm/safe_text.c $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) \
    ../bin/swm-wl/wl_f7.h ../bin/swm-wl/wl_fscreen.h \
    ../lib/libswm/safe_text.h

# dev.vm's bus, both ends: its agent on a fake sysfs, the compositor's table.
$(B)/test_dev_agent: ../bin/swm-wl/wl_devvm.c $(LIBSESSION) $(LIBBUS) \
    $(LIBCOMPAT) ../lib/libsession/dev_agent.h ../bin/swm-wl/wl_devvm.h

# dev.vm's redirect with real frames in a netns (root; a skip without).
$(B)/test_nl_redirect: $(LIBSESSION) $(LIBCOMPAT) ../lib/libsession/net_nl.h

# The uplink's measure on metal (uplink_bench.c): static, for a session
# VM, a byol box and a LAN host alike; its suite runs it on loopback.
$(B)/uplink_bench: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -pthread -o $@ uplink_bench.c $(LIBCOMPAT)
$(B)/uplink_bench: uplink_bench.c ../lib/libcompat/rw.h $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)
$(B)/test_uplink_bench: $(LIBCOMPAT)

# The monitor's answers judged on now (wl_answer.c): its callers' rules.
$(B)/test_wl_answer: ../bin/swm-wl/wl_answer.c $(LIBCOMPAT) \
    ../bin/swm-wl/wl_answer.h ../bin/swm-wl/wl_fscreen.h

# F9's device table on a NUC's functions and GPU_STATUS.
$(B)/test_f9_table: ../bin/swm-wl/wl_f9.c ../bin/swm-wl/wl_answer.c \
    ../bin/swm-wl/wl_f7.c ../bin/swm-wl/wl_fscreen.c \
    ../lib/libswm/safe_text.c $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) \
    ../bin/swm-wl/wl_f9.h ../bin/swm-wl/wl_f7.h ../bin/swm-wl/wl_answer.h \
    ../bin/swm-wl/wl_fscreen.h

$(B)/test_vmm_serial: ../vmm/serial.c ../vmm/vmm.h

$(B)/test_acpi: ../vmm/acpi.c ../vmm/acpi.h ../vmm/vmm.h

# pci.c on fake functions and a fake KVM (test_pci.c's ioctl), with the
# VMM's filter for its route rule.
$(B)/test_pci: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(PCI_SRCS)
$(B)/test_pci: $(PCI_SRCS) ../vmm/pci.h ../vmm/vmm.h \
    ../lib/libsession/seccomp.h $(MKDEPS) | $(B)
	$(cmd_cc)

# The entropy device on virtio-pci, on the bus, a fake KVM and a fake
# getrandom (test_vrng.c's), the test playing the guest's driver.
VRNG_SRCS = test_vrng.c ../vmm/virtio_rng.c ../vmm/virtio_pci.c ../vmm/pci.c tally.c
$(B)/test_vrng: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(VRNG_SRCS) $(RO)/virtqueue.o
$(B)/test_vrng: $(VRNG_SRCS) $(RO)/virtqueue.o ../vmm/virtio_pci.h \
    ../vmm/pci.h ../vmm/vmm.h ../vmm/virtqueue.h ../vmm/virtio_mmio.h $(MKDEPS) | $(B)
	$(cmd_cc)

# A whole GPU's setup and its function on the bus (vfio.c, pci.c) on a fake
# VFIO and a fake KVM (test_vfio.c's ioctl, pwritev, preadv, ppoll and
# clock_nanosleep), with kvm.c's run for the signals' exit codes and
# EFAULT's, and the VMM's filter for its rules with -V.
$(B)/test_vfio: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(VFIO_SRCS)
$(B)/test_vfio: $(VFIO_SRCS) ../vmm/vmm.h ../vmm/vmm_exit.h ../vmm/pci.h \
    ../lib/libsession/seccomp.h $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/test_vmm_load: ../vmm/kvm.c ../vmm/serial.c ../vmm/arch_x86_64.c \
    ../vmm/pci.c ../vmm/acpi.c ../lib/libdigest/sha256.c \
    ../vmm/virtio_console.c ../vmm/vgfx_trunk.c ../vmm/virtio_blk.c \
    ../vmm/virtio_fs.c ../vmm/virtio_balloon.c ../vmm/virtio_gpu.c \
    ../vmm/virtio_net.c ../vmm/fuse_srv.c $(RO)/virtqueue.o \
    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/vmm.h \
    ../vmm/pci.h ../lib/libsession/net_switch.h ../vmm/bzimage.h \
    ../vmm/acpi.h ../lib/libdigest/sha256.h
$(B)/test_vmm_load: private LDFLAGS += -pthread

$(B)/test_sha256: ../lib/libdigest/sha256.c ../lib/libdigest/sha256.h

$(B)/test_seccomp: ../lib/libsession/seccomp.c \
    ../lib/libsession/seccomp_app.c ../lib/libsession/seccomp_dom0.c \
    ../lib/libsession/seccomp.h ../lib/libsession/seccomp_app.h \
    ../lib/libsession/seccomp_dom0.h

$(B)/test_vmm_fb: $(LIBBUS) $(LIBCOMPAT)

$(B)/test_seat: $(LIBSESSION) $(LIBCOMPAT)

$(B)/test_ns_security: $(LIBSESSION) $(LIBCOMPAT) root_store.h

$(B)/ns_verifier: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ ns_verifier.c
$(B)/ns_verifier: ns_verifier.c $(MKDEPS) | $(B)
	$(cmd_cc)

# Network truth probe — static so it runs on any distro root.
# A root suite's own box: its cgroup, network, /run and /tmp (runbox.c).
# BOX runs a root suite in one, as root; BOXU as the user, a suite that
# calls sudo itself.  Two runs of a suite, one checkout's or two, at once.
# The box's network is loopback alone, so a suite that needs the network
# runs outside it, in the host's network namespace: test_install and
# test_boot (the mirror), test_container_e2e (its host-net legs) and
# test_vm_sandbox (DNS over the NAT).  Those make taps, nat entries and
# scrotwm/<session> cgroups on the host: one run of them at a time,
# any checkout's, under the host's lock (HOST), as are the root suites
# that run no box for another reason: test_ns_security and
# test_gpu_group (sessions on the host), test_dom0_noexec run by the user
# (its nstest cgroup, test_ns_security's name), test_seat_monitor (it
# stops the system seat manager).
HOST = flock /tmp/scrotwmos-host.lock
BOX = sudo -n --preserve-env $(B)/runbox
BOXU = $(BOX) -u
$(B)/runbox: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) $(TA_MAP) -o $@ runbox.c $(COMPAT)
$(B)/runbox: runbox.c $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)
	@$(call keep_cmd,$(cmd_cc))

# test_ttd.sh's point held in its suspend (point_hold.c).
$(B)/point_hold: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) \
    -o $@ point_hold.c
$(B)/point_hold: point_hold.c $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/netprobe: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ netprobe.c
$(B)/netprobe: netprobe.c $(MKDEPS) | $(B)
	$(cmd_cc)

# A hostile client of swmtool ct's place helper (test_ct_rootless's).
$(B)/place_poke: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ place_poke.c
$(B)/place_poke: place_poke.c ../installer/ct.h ../installer/sv.h \
    ../installer/vm.h $(MKDEPS) | $(B)
	$(cmd_cc)

# A raw Ethernet frame sent, or frames holding a mark counted
# (test_byol_vmnat's pins) -- static, run in the test's namespaces.
$(B)/frame_send: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ frame_send.c
$(B)/frame_send: frame_send.c $(MKDEPS) | $(B)
	$(cmd_cc)

# Seccomp truth probe — static, same reason.
$(B)/secprobe: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ secprobe.c
$(B)/secprobe: secprobe.c $(MKDEPS) | $(B)
	$(cmd_cc)

# A daemon that ignores TERM: the KILL escalation's only real target.
# Static: test_session's vm_pdeathsig runs it as a VMM, in a VMM's empty
# root, where there is no loader (and remade when this rule changes: a
# dynamic copy fails there only at exec).
$(B)/ignore_term: private cmd_cc = $(CC) $(CFLAGS) -fPIE $(LDFLAGS) -static-pie -o $@ ignore_term.c
$(B)/ignore_term: ignore_term.c $(MKDEPS) | $(B)
	$(cmd_cc)

# An X11 Chromium's browser, its SIGHUP's sender logged
# (test_compositor_e2e 9x).
$(B)/hup_probe: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ hup_probe.c
$(B)/hup_probe: hup_probe.c $(MKDEPS) | $(B)
	$(cmd_cc)

# A VMM's jail seen from inside (test_session's vm_jail): run as a VMM, in
# a VMM's empty root, so static too.
$(B)/vmjail_probe: private cmd_cc = $(CC) $(CFLAGS) -fPIE $(LDFLAGS) -static-pie -o $@ vmjail_probe.c
$(B)/vmjail_probe: vmjail_probe.c $(MKDEPS) | $(B)
	$(cmd_cc)

# A vmm-gfx's jail seen from inside (test_session's gfx_jail), the same.
$(B)/gfxjail_probe: private cmd_cc = $(CC) $(CFLAGS) -fPIE $(LDFLAGS) -static-pie -o $@ gfxjail_probe.c
$(B)/gfxjail_probe: gfxjail_probe.c $(MKDEPS) | $(B)
	$(cmd_cc)

# A daemon that handshakes then writes junk: drives the compositor's
# recv-error funnel, the path a clean crash (HANGUP) never takes.
$(B)/garbage_session: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ garbage_session.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
$(B)/garbage_session: garbage_session.c $(LIBBUS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# A daemon that lies about a job (test_ctl.sh): the compositor drops it.
$(B)/lying_session: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ lying_session.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
$(B)/lying_session: lying_session.c $(LIBBUS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)
# A control socket client that asks nothing (test_ctl.sh): not approved.
$(B)/ctl_idle: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ ctl_idle.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
$(B)/ctl_idle: ctl_idle.c $(LIBBUS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# A session whose window's buffer is larger than the window
# (test_bus_crop.sh): dom0 shows none of it past the box.
$(B)/big_session: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ big_session.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
$(B)/big_session: big_session.c $(LIBBUS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# A session of a bus minor of its own that sends frame buffers dom0
# must refuse (test_dom0_globals.sh).
$(B)/buf_session: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ buf_session.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
$(B)/buf_session: buf_session.c $(LIBBUS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# A session of a bus minor of its own with a menu open, that says each
# POINTER it gets (test_compositor_e2e 9w).
$(B)/menu_session: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ menu_session.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
$(B)/menu_session: menu_session.c $(LIBBUS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# A session whose pid dies while a child keeps the bus open: SIGCHLD
# with no hangup — the only deterministic driver of the sweep's
# reaped-pid stamp.
$(B)/linger_session: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ linger_session.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
$(B)/linger_session: linger_session.c $(LIBBUS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/test_launch_app: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_launch_app.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)
$(B)/test_launch_app: test_launch_app.c root_store.h $(LIBSESSION) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/test_session_ns: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_session_ns.c \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
$(B)/test_session_ns: test_session_ns.c root_store.h $(LIBSESSION) $(LIBBUS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# A fuzzer is its own source, built with the sources it names on a line
# of its own and FUZZ_CFLAGS, its own flags as a private variable there.
# One with a link of its own keeps its own recipe.  On the tree's base,
# then -O1, the sanitizers' level, and BANNED; not STRICT:
# LLVMFuzzerTestOneInput is libFuzzer's, with no prototype.
FUZZ_FLAGS = $(TREE_BASE) $(BANNED) -O1 -fsanitize=fuzzer,address,undefined \
	-fno-sanitize-recover=undefined -pthread
$(B)/fuzz_%: private cmd_cc = clang $(FUZZ_FLAGS) $(FUZZ_CFLAGS) -o $@ $(filter %.c %.o,$^)
$(B)/fuzz_%: fuzz_%.c $(MKDEPS) | $(B)
	$(cmd_cc)

# libFuzzer harness, needs clang.
# bus_msg.c built in from source, so the fuzzer sees the validators'
# branches and steers into them; undefined behavior aborts the run.  It
# starts from the seeds in fuzz_bus_msg.corpus -- one good record of each
# kind a validator judges, which random bytes would not find -- and
# writes what it learns, and any input that fails, to the build, never
# the tree.
# check runs fuzz-check: a fixed seed and a fixed count, so the same
# tree searches the same inputs every time, in a few seconds, into a
# directory it empties first.  `make fuzz` searches on, a minute at a
# time; an input it fails on, once fixed, is copied into the tree's
# corpus, and fuzz-check replays it from then on.
$(B)/fuzz_bus_msg: ../lib/libbus/bus_msg.c ../lib/libbus/bus_msg.h

# The GPU device the same way:
# virtio_gpu.c and virtqueue.c built in from source, on guest RAM and a
# pixel window between guard pages, the 3D paths' peer the fake vmm-gfx;
# its corpus one good chain of each command.  An input may hold the
# largest command the device takes (-max_len).
$(B)/fuzz_vgpu: vgfx_fake.c ../vmm/virtio_gpu.c ../vmm/virtqueue.c \
    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c vgfx_fake.h \
    ../vmm/vmm.h ../vmm/pci.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h \
    ../vmm/vgpu_wire.h ../lib/libsession/net_switch.h

# The same device from its other side: vmm-gfx's bytes on the -R socket,
# at setup and with chains held, to the VMM's reader.  Its corpus
# one good answer of each kind and one of each refusal.
$(B)/fuzz_vgfx: vgfx_fake.c ../vmm/virtio_gpu.c ../vmm/virtqueue.c \
    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c vgfx_fake.h \
    ../vmm/vmm.h ../vmm/pci.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h \
    ../vmm/vgpu_wire.h ../lib/libsession/net_switch.h

# vmm-gfx's reader: the VMM's bytes to
# bin/vmm-gfx/gfx.c on the fake virglrenderer of test_vgfx.  Its corpus
# one good run of each message and the refusals the fake gives.
$(B)/fuzz_vgfx_wire: vgfx_virgl.c ../bin/vmm-gfx/gfx.c \
    ../lib/libsession/net_rec.c vgfx_virgl.h virgl/virglrenderer.h \
    ../bin/vmm-gfx/gfx.h ../vmm/vgpu_wire.h ../vmm/vgpu_frame.h \
    ../vmm/virtio_mmio.h
$(B)/fuzz_vgfx_wire: private FUZZ_CFLAGS += -D_GNU_SOURCE -Ivirgl

# vmm-gfx's frame channel: vgf_check and
# the compositor's bytes to the export, between the VMM's creates and
# unrefs, on the same fakes.  Its corpus one good EXPORT of each answer,
# on both paths, and one message of each kind the channel closes on.
$(B)/fuzz_vgfx_frame: vgfx_virgl.c ../bin/vmm-gfx/gfx.c \
    ../lib/libsession/net_rec.c vgfx_virgl.h virgl/virglrenderer.h \
    ../bin/vmm-gfx/gfx.h ../vmm/vgpu_wire.h ../vmm/vgpu_frame.h \
    ../vmm/virtio_mmio.h
$(B)/fuzz_vgfx_frame: private FUZZ_CFLAGS += -D_GNU_SOURCE -Ivirgl

# The screen's import channel: swm-wl's
# IMPORT and DROP and raw bytes with descriptors, between the guest's
# blobs of the import half, on the same fakes.  Its corpus one good
# IMPORT, blob, EXPORT and DROP, and one message of each kind the
# channel closes on.
$(B)/fuzz_vgfx_import: vgfx_virgl.c ../bin/vmm-gfx/gfx.c \
    ../lib/libsession/net_rec.c vgfx_virgl.h virgl/virglrenderer.h \
    ../bin/vmm-gfx/gfx.h ../vmm/vgpu_wire.h ../vmm/vgpu_frame.h \
    ../vmm/virtio_mmio.h
$(B)/fuzz_vgfx_import: private FUZZ_CFLAGS += -D_GNU_SOURCE -Ivirgl

# The PCI bus's config space and BARs:
# pci.c built in from source, on two fake functions and the virtio-pci
# transport (virtio_pci.c, with virtqueue.c, from source too), against
# the harness's model of config space and the decode table it builds
# from it.  Its corpus: the VMM's placement read and sized in Linux's
# order, BARs moved over each other and back, across each window's end,
# between the windows and past the 64-bit one, the last BAR register
# moved as a 32-bit BAR and as a 64-bit BAR's high half, and accesses
# of every width at a BAR's edges; MSI-X: Linux's bring-up of both
# tables, entries off the allowlist, table and PBA accesses of every
# width and place, and a table moved over another BAR and fired at; and
# the virtio function: a driver's bring-up, a chain answered, and one
# held while Bus Master Enable is clear and served when it is set.  A
# function passed through, vfio.c
# built in from source on the harness's fake VFIO, takes the same
# records, its MSI and MSI-X with them.
$(B)/fuzz_pci: ../vmm/pci.c ../vmm/virtio_pci.c ../vmm/virtqueue.c \
    ../vmm/vfio.c ../lib/libsession/vfio_place.c ../vmm/pci.h ../vmm/vmm.h \
    ../vmm/acpi.h ../lib/libsession/vfio_place.h ../vmm/virtio_pci.h \
    ../vmm/virtqueue.h ../vmm/virtio_mmio.h
$(B)/fuzz_pci: private FUZZ_CFLAGS += -Wall -Wextra -Werror

# The gfx VM's trunk on the VMM's side: the
# gfx VM's stream down, or clients' messages up, to four real ports;
# or the GEM leg's stream and the slots' frame channels' replies.
$(B)/fuzz_vgfx_trunk: ../vmm/vgfx_trunk.c ../lib/libsession/net_switch.c \
    ../lib/libsession/net_rec.c ../vmm/vgpu_trunk.h ../vmm/vgpu_wire.h \
    ../vmm/vgpu_frame.h
$(B)/fuzz_vgfx_trunk: private FUZZ_CFLAGS += -Wall -Wextra -Werror

# The gfx VM's reader of its trunk: the
# trunk as read, in chunks.
$(B)/fuzz_gfxvm_agent: ../lib/libsession/gfxvm_agent.c \
    ../lib/libsession/gfxvm_agent.h ../vmm/vgpu_trunk.h
$(B)/fuzz_gfxvm_agent: private FUZZ_CFLAGS += -Wall -Wextra -Werror

# The chain walk, a ring and its indirect tables in guest RAM, against a
# walk written from the spec.  Its corpus one good direct chain, one good
# table, one of each refusal.
$(B)/fuzz_vq_chain: ../vmm/virtqueue.c ../vmm/virtqueue.h \
    ../vmm/virtio_mmio.h ../vmm/vmm.h
$(B)/fuzz_vq_chain: private FUZZ_CFLAGS += -Wall -Wextra -Werror

# GPU hang blame's parser and join: records
# split at NUL bytes, each parsed and joined; its corpus the fixture
# records of mon_hang/.
$(B)/fuzz_mon_hang: ../lib/libsession/mon_hang.c ../lib/libsession/mon_hang.h
$(B)/fuzz_mon_hang: private FUZZ_CFLAGS += -Wall -Wextra -Werror

# swmtool vm's readers (installer/vm_conf.c, vm_qmp.c): a VM's YAML through
# libyaml's events, its link libyaml's; QMP's lines.  Their corpora are VMs
# as a user writes them and qemu's own lines.
$(B)/fuzz_vm_conf: private cmd_cc = clang $(FUZZ_FLAGS) $(FUZZ_CFLAGS) -o $@ \
		$(filter %.c %.o,$^) -lyaml
$(B)/fuzz_vm_conf: ../installer/vm_conf.c ../installer/vm_nic.c \
    ../installer/vm.h ../installer/ct.h ../installer/sv.h \
    ../lib/libsession/net_nat.h
$(B)/fuzz_vm_conf: private FUZZ_CFLAGS += -Wall -Wextra -Werror -D_GNU_SOURCE
$(B)/fuzz_vm_qmp: ../installer/vm_qmp.c ../installer/vm.h
$(B)/fuzz_vm_qmp: private FUZZ_CFLAGS += -Wall -Wextra -Werror

# vkr's decoder, Venus's in virglrenderer:
# vkr_cs.c and vkr_transport.c from the pinned source as
# virglrenderer.patch leaves it, which mk/agent.mk fetches, unpacks,
# patches and checks for the host (its .src target), built in beside the
# harness under the same sanitizers, with the headers meson would write
# (vkr/).  Every other command's dispatch is a stub, one for each the
# protocol lists (fuzz_vkr_cs_stubs.h, made from its header).  Its corpus:
# one stream of each transport command, one past its blob, one of whole
# commands the whole of its blob, and one of whole commands the whole of
# a blob past the copy's base, raced and not, and past it.
AGENT_B = $(abspath $(BUILDDIR))
VKR_VER := $(shell awk '$$1 == "virglrenderer" { print $$2 }' \
	../bin/swm-wl/upstream)
VKR_SRC = $(AGENT_B)/dom0/host-src/virglrenderer-$(VKR_VER)/src
VKR_STAMP = $(AGENT_B)/dom0/virglrenderer.src
VKR_INC = -Ivkr -isystem $(VKR_SRC) -isystem $(VKR_SRC)/venus \
	-isystem $(VKR_SRC)/mesa -isystem $(VKR_SRC)/mesa/compat \
	-isystem $(VKR_SRC)/mesa/pipe -isystem $(VKR_SRC)/mesa/util \
	-isystem $(VKR_SRC)/gallium/include \
	-isystem $(VKR_SRC)/gallium/auxiliary -isystem $(VKR_SRC)/drm
$(VKR_STAMP): ../mk/agent.mk ../bin/swm-wl/upstream \
    ../bin/swm-wl/virglrenderer.patch ../bin/swm-wl/virglrenderer.audit \
    ../mk/virgl-audit.keys
	$(MAKE) -f ../mk/agent.mk BUILDDIR=$(AGENT_B) $@
$(B)/fuzz_vkr_cs_stubs.h: $(VKR_STAMP) | $(B)
	awk 'BEGIN { print "/* Made by regress/Makefile from" \
	    " vn_protocol_renderer_defines.h. */" } \
	    match($$0, /\(\*dispatch_vk[A-Za-z0-9]+\)/) { \
	    n = substr($$0, RSTART + 11, RLENGTH - 12); c[++k] = n; \
	    print "static void\nstub_" n "(struct vn_dispatch_context *d," \
	    " struct vn_command_" n " *a)\n{\n\t(void)a;\n\tstub(d);\n}\n" } \
	    END { print "static void\nstubs_set(struct vn_dispatch_context" \
	    " *d)\n{"; for (i = 1; i <= k; i++) print "\td->dispatch_" \
	    c[i] " = stub_" c[i] ";"; print "}" }' \
	    $(VKR_SRC)/venus/venus-protocol/vn_protocol_renderer_defines.h > $@
$(B)/vkr_%.o: private cmd_cc = clang $(subst =fuzzer,=fuzzer-no-link,$(FUZZ_FLAGS)) -std=gnu11 -w \
		-D_GNU_SOURCE -DNDEBUG $(VKR_INC) -c -o $@ \
		$(VKR_SRC)/venus/vkr_$*.c
$(B)/vkr_%.o: $(VKR_STAMP) vkr/config.h vkr/virgl-version.h $(MKDEPS) | $(B)
	$(cmd_cc)
$(B)/fuzz_vkr_cs: private cmd_cc = clang $(FUZZ_FLAGS) -std=gnu11 -Wall -Wextra -Werror -D_GNU_SOURCE \
		-DNDEBUG -I$(B) $(VKR_INC) -o $@ fuzz_vkr_cs.c \
		$(B)/vkr_cs.o $(B)/vkr_transport.o
$(B)/fuzz_vkr_cs: fuzz_vkr_cs.c $(B)/fuzz_vkr_cs_stubs.h $(B)/vkr_cs.o \
    $(B)/vkr_transport.o $(MKDEPS) | $(B)
	$(cmd_cc)

# virglrenderer's i915 backend, i915_ccmd.c from the same patched host
# source, on a fake drmIoctl and stubs of the drm context's calls
# (test_vgfx_i915.c): what the guest's execbuffer gives i915.
I915_INC = -Ivkr -isystem $(VKR_SRC) -isystem $(VKR_SRC)/drm \
	-isystem $(VKR_SRC)/drm/drm-uapi -isystem $(VKR_SRC)/drm/i915 \
	-isystem $(VKR_SRC)/mesa -isystem $(VKR_SRC)/mesa/compat \
	-isystem $(VKR_SRC)/mesa/util -isystem $(VKR_SRC)/mesa/pipe \
	-isystem $(VKR_SRC)/gallium/include \
	$(patsubst -I%,-isystem %,$(shell pkg-config --cflags libdrm))
$(B)/i915_ccmd.o: private cmd_cc = $(CC) -w $(TREE_BASE) -std=gnu11 -D_GNU_SOURCE -DENABLE_DRM \
	    -DENABLE_DRM_I915 \
		$(I915_INC) -c -o $@ $(VKR_SRC)/drm/i915/i915_ccmd.c
$(B)/i915_ccmd.o: $(VKR_STAMP) vkr/config.h vkr/virgl-version.h $(MKDEPS) | $(B)
	$(cmd_cc)
$(B)/test_vgfx_i915: $(B)/i915_ccmd.o
$(B)/test_vgfx_i915: private CFLAGS += -std=gnu11 -D_GNU_SOURCE \
    -DENABLE_DRM -DENABLE_DRM_I915 $(I915_INC)

# vkr's bound of VkInstances and VkDevices: vkr_instance.c, vkr_device.c
# and vkr_physical_device.c from the same patched host source, on a fake
# driver and stubs of the rest of vkr (test_vgfx_vkr.c).
VKRC_OBJS = $(B)/vkrc_instance.o $(B)/vkrc_device.o \
	$(B)/vkrc_physical_device.o
$(B)/vkrc_%.o: private cmd_cc = $(CC) -w $(TREE_BASE) -std=gnu11 -D_GNU_SOURCE $(VKR_INC) -c -o $@ \
		$(VKR_SRC)/venus/vkr_$*.c
$(B)/vkrc_%.o: $(VKR_STAMP) vkr/config.h vkr/virgl-version.h $(MKDEPS) | $(B)
	$(cmd_cc)
$(B)/test_vgfx_vkr: $(VKRC_OBJS)
$(B)/test_vgfx_vkr: private CFLAGS += -std=gnu11 -D_GNU_SOURCE $(VKR_INC)
$(B)/test_vgfx_vkr: private LDLIBS += -pthread
# The same, as the gfx VM's virglrenderer compiles them (SWM_GFXVM).
VKRG_OBJS = $(VKRC_OBJS:$(B)/vkrc_%=$(B)/vkrg_%)
$(B)/vkrg_%.o: private cmd_cc = $(CC) -w $(TREE_BASE) -std=gnu11 -D_GNU_SOURCE -DSWM_GFXVM $(VKR_INC) \
	    -c -o $@ \
		$(VKR_SRC)/venus/vkr_$*.c
$(B)/vkrg_%.o: $(VKR_STAMP) vkr/config.h vkr/virgl-version.h $(MKDEPS) | $(B)
	$(cmd_cc)
$(B)/test_vgfx_vkr_gfxvm: private cmd_cc = $(CC) $(CFLAGS) -std=gnu11 -D_GNU_SOURCE -DSWM_GFXVM $(VKR_INC) \
		$(LDFLAGS) -o $@ test_vgfx_vkr.c $(RO)/tally.o $(VKRG_OBJS) -pthread
$(B)/test_vgfx_vkr_gfxvm: test_vgfx_vkr.c $(RO)/tally.o $(VKRG_OBJS) $(MKDEPS) | $(B)
	$(cmd_cc)

fuzz: $(B)/fuzz_bus_msg $(B)/fuzz_vgpu $(B)/fuzz_vgfx $(B)/fuzz_vgfx_wire \
    $(B)/fuzz_vgfx_frame $(B)/fuzz_vgfx_import $(B)/fuzz_vkr_cs $(B)/fuzz_pci $(B)/fuzz_mon_hang $(B)/fuzz_vgfx_trunk $(B)/fuzz_gfxvm_agent \
    $(B)/fuzz_vq_chain $(B)/fuzz_vm_conf $(B)/fuzz_vm_qmp
	mkdir -p $(B)/fuzz_bus_msg.corpus $(B)/fuzz_vgpu.corpus \
		$(B)/fuzz_vgfx.corpus $(B)/fuzz_vgfx_wire.corpus \
		$(B)/fuzz_vgfx_frame.corpus $(B)/fuzz_vgfx_import.corpus \
		$(B)/fuzz_vkr_cs.corpus \
		$(B)/fuzz_pci.corpus $(B)/fuzz_mon_hang.corpus \
		$(B)/fuzz_vgfx_trunk.corpus $(B)/fuzz_gfxvm_agent.corpus \
		$(B)/fuzz_vq_chain.corpus $(B)/fuzz_vm_conf.corpus \
		$(B)/fuzz_vm_qmp.corpus
	$(B)/fuzz_bus_msg -max_total_time=60 -artifact_prefix=$(B)/ \
		$(B)/fuzz_bus_msg.corpus fuzz_bus_msg.corpus
	$(B)/fuzz_vgpu -max_total_time=60 -max_len=270000 -close_fd_mask=2 \
		-artifact_prefix=$(B)/ $(B)/fuzz_vgpu.corpus fuzz_vgpu.corpus
	$(B)/fuzz_vgfx -max_total_time=60 -max_len=8192 -close_fd_mask=2 \
		-artifact_prefix=$(B)/ $(B)/fuzz_vgfx.corpus fuzz_vgfx.corpus
	$(B)/fuzz_vgfx_wire -max_total_time=60 -max_len=40000 -close_fd_mask=2 \
		-artifact_prefix=$(B)/ $(B)/fuzz_vgfx_wire.corpus \
		fuzz_vgfx_wire.corpus
	$(B)/fuzz_vgfx_frame -max_total_time=60 -max_len=4096 -close_fd_mask=2 \
		-artifact_prefix=$(B)/ $(B)/fuzz_vgfx_frame.corpus \
		fuzz_vgfx_frame.corpus
	$(B)/fuzz_vgfx_import -max_total_time=60 -max_len=4096 \
		-close_fd_mask=2 -artifact_prefix=$(B)/ \
		$(B)/fuzz_vgfx_import.corpus fuzz_vgfx_import.corpus
	$(B)/fuzz_vkr_cs -max_total_time=60 -max_len=8192 -close_fd_mask=2 \
		-artifact_prefix=$(B)/ $(B)/fuzz_vkr_cs.corpus \
		fuzz_vkr_cs.corpus
	$(B)/fuzz_pci -max_total_time=60 -close_fd_mask=2 \
		-artifact_prefix=$(B)/ $(B)/fuzz_pci.corpus fuzz_pci.corpus
	$(B)/fuzz_mon_hang -max_total_time=60 -max_len=8192 \
		-artifact_prefix=$(B)/ $(B)/fuzz_mon_hang.corpus \
		fuzz_mon_hang.corpus
	$(B)/fuzz_vgfx_trunk -max_total_time=60 -max_len=70000 \
		-artifact_prefix=$(B)/ $(B)/fuzz_vgfx_trunk.corpus \
		fuzz_vgfx_trunk.corpus
	$(B)/fuzz_gfxvm_agent -max_total_time=60 -max_len=65536 \
		-artifact_prefix=$(B)/ $(B)/fuzz_gfxvm_agent.corpus \
		fuzz_gfxvm_agent.corpus
	$(B)/fuzz_vq_chain -max_total_time=60 -max_len=4096 \
		-close_fd_mask=2 -artifact_prefix=$(B)/ \
		$(B)/fuzz_vq_chain.corpus fuzz_vq_chain.corpus
	$(B)/fuzz_vm_conf -max_total_time=60 -max_len=4096 \
		-artifact_prefix=$(B)/ $(B)/fuzz_vm_conf.corpus \
		fuzz_vm_conf.corpus
	$(B)/fuzz_vm_qmp -max_total_time=60 -max_len=4096 \
		-artifact_prefix=$(B)/ $(B)/fuzz_vm_qmp.corpus \
		fuzz_vm_qmp.corpus

# Each harness run under -close_fd_mask=2 writes BUG's reason to a copy
# of stderr made before the mask.  SWM_FUZZ_BUG makes the harness BUG on
# its first input with the variable's value: the run must fail and the
# reason must be in its log.
fuzz-check: $(B)/fuzz_bus_msg $(B)/fuzz_vgpu $(B)/fuzz_vgfx \
    $(B)/fuzz_vgfx_wire $(B)/fuzz_vgfx_frame $(B)/fuzz_vgfx_import \
    $(B)/fuzz_vkr_cs $(B)/fuzz_pci $(B)/fuzz_mon_hang $(B)/fuzz_vgfx_trunk \
    $(B)/fuzz_gfxvm_agent $(B)/fuzz_vq_chain $(B)/fuzz_vm_conf $(B)/fuzz_vm_qmp
	rm -rf $(B)/fuzz_check
	mkdir -p $(B)/fuzz_check/bus $(B)/fuzz_check/vgpu \
		$(B)/fuzz_check/vgfx $(B)/fuzz_check/vgfx_wire \
		$(B)/fuzz_check/vgfx_frame $(B)/fuzz_check/vgfx_import \
		$(B)/fuzz_check/vkr_cs \
		$(B)/fuzz_check/pci $(B)/fuzz_check/mon_hang \
		$(B)/fuzz_check/vgfx_trunk $(B)/fuzz_check/gfxvm_agent \
		$(B)/fuzz_check/vq_chain $(B)/fuzz_check/vm_conf \
		$(B)/fuzz_check/vm_qmp
	$(B)/fuzz_bus_msg -seed=1 -runs=2000000 -artifact_prefix=$(B)/ \
		$(B)/fuzz_check/bus fuzz_bus_msg.corpus
	$(B)/fuzz_vgpu -seed=1 -runs=50000 -max_len=270000 \
		-close_fd_mask=2 -artifact_prefix=$(B)/ $(B)/fuzz_check/vgpu \
		fuzz_vgpu.corpus
	$(B)/fuzz_vgfx -seed=1 -runs=5000 -max_len=8192 \
		-close_fd_mask=2 -artifact_prefix=$(B)/ $(B)/fuzz_check/vgfx \
		fuzz_vgfx.corpus
	$(B)/fuzz_vgfx_wire -seed=1 -runs=20000 -max_len=40000 \
		-close_fd_mask=2 -artifact_prefix=$(B)/ \
		$(B)/fuzz_check/vgfx_wire fuzz_vgfx_wire.corpus
	$(B)/fuzz_vgfx_frame -seed=1 -runs=20000 -max_len=4096 \
		-close_fd_mask=2 -artifact_prefix=$(B)/ \
		$(B)/fuzz_check/vgfx_frame fuzz_vgfx_frame.corpus
	$(B)/fuzz_vgfx_import -seed=1 -runs=20000 -max_len=4096 \
		-close_fd_mask=2 -artifact_prefix=$(B)/ \
		$(B)/fuzz_check/vgfx_import fuzz_vgfx_import.corpus
	$(B)/fuzz_vkr_cs -seed=1 -runs=20000 -max_len=8192 \
		-close_fd_mask=2 -artifact_prefix=$(B)/ $(B)/fuzz_check/vkr_cs \
		fuzz_vkr_cs.corpus
	$(B)/fuzz_pci -seed=1 -runs=5000 -close_fd_mask=2 \
		-artifact_prefix=$(B)/ $(B)/fuzz_check/pci fuzz_pci.corpus
	$(B)/fuzz_mon_hang -seed=1 -runs=500000 -max_len=8192 \
		-artifact_prefix=$(B)/ $(B)/fuzz_check/mon_hang \
		fuzz_mon_hang.corpus
	$(B)/fuzz_vgfx_trunk -seed=1 -runs=200000 -max_len=70000 \
		-artifact_prefix=$(B)/ $(B)/fuzz_check/vgfx_trunk \
		fuzz_vgfx_trunk.corpus
	$(B)/fuzz_gfxvm_agent -seed=1 -runs=500000 -max_len=65536 \
		-artifact_prefix=$(B)/ $(B)/fuzz_check/gfxvm_agent \
		fuzz_gfxvm_agent.corpus
	$(B)/fuzz_vq_chain -seed=1 -runs=500000 -max_len=4096 \
		-close_fd_mask=2 -artifact_prefix=$(B)/ \
		$(B)/fuzz_check/vq_chain fuzz_vq_chain.corpus
	$(B)/fuzz_vm_conf -seed=1 -runs=200000 -max_len=4096 \
		-artifact_prefix=$(B)/ $(B)/fuzz_check/vm_conf \
		fuzz_vm_conf.corpus
	$(B)/fuzz_vm_qmp -seed=1 -runs=500000 -max_len=4096 \
		-artifact_prefix=$(B)/ $(B)/fuzz_check/vm_qmp \
		fuzz_vm_qmp.corpus
	@mkdir -p $(B)/fuzz_check/bug
	@for f in fuzz_vgfx_wire fuzz_vgfx_frame fuzz_vgfx_import fuzz_vkr_cs \
	    fuzz_pci fuzz_vq_chain; do \
		if SWM_FUZZ_BUG="forced by fuzz-check" $(B)/$$f -runs=1 \
		    -close_fd_mask=2 -artifact_prefix=$(B)/fuzz_check/bug/ \
		    > $(B)/fuzz_check/bug/$$f.log 2>&1; then \
			echo "FAIL: $$f: a forced BUG did not end the run"; \
			exit 1; \
		fi; \
		grep -qx "$$f: forced by fuzz-check" \
		    $(B)/fuzz_check/bug/$$f.log || { echo "FAIL: $$f: a" \
		    "BUG's reason is not in the log under -close_fd_mask=2"; \
		    exit 1; }; \
		echo "PASS: $$f: a BUG's reason reaches the log under" \
		    "-close_fd_mask=2"; \
	done

# Coverage of the files held to 100%: each built --coverage beside its
# test, then gcov's line, branch and call totals (-n: no .gcov files
# written), and the target fails unless every one is 100%; check runs
# it, so make test does.  No sanitizer here: its own branches would
# count as the code's; the check builds are the ones that trap.
# COVER_GATE reads one file's block of the totals.
COVER = $(B)/cover
COVER_GATE = awk -v file=$(1) 'index($$0, "File ") == 1 && \
	    index($$0, file) { f = 1; print; next } \
	    f { print; n++; if ($$0 !~ /100\.00%|^No calls/) bad = 1 } \
	    f && /^(Calls executed|No calls)/ { exit } \
	    END { exit (n == 0 || bad) }' $(2) || \
	    { echo "$(1): coverage is not 100%"; exit 1; }
# The net device's cost, tap and trunk (bench_vnet.c): numbers, not a
# verdict, so not in check.
bench-vnet: $(B)/bench_vnet
	$(B)/bench_vnet

# The trunk's agent, DEL to DROPPED (vm_wire_test -B): numbers, not a
# verdict; KVM and the netvm blob (make kernel).
bench-trunk: $(B)/vm_wire_test
	$(B)/vm_wire_test -B 1000

$(B)/bench_vnet: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ bench_vnet.c \
		../vmm/virtio_net.c $(RO)/virtqueue.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c
$(B)/bench_vnet: bench_vnet.c ../vmm/virtio_net.c $(RO)/virtqueue.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/vmm.h ../lib/libsession/net_switch.h $(MKDEPS) | $(B)
	$(cmd_cc)

# One measured run: $(2), the suite, with the tally and $(3), the sources
# measured, built with coverage as $(COVER)/$(1) -- $(6) its own flags,
# $(4) what else it links -- and run with $(5); then each of $(3) read
# and held to the gate.
define nl


endef
define cover_run
$(CC) $(CFLAGS) $(6) -O0 --coverage -o $(COVER)/$(1) $(2) tally.c $(3) $(4)
$(COVER)/$(1) $(5)
gcov -n -b -c $(foreach s,$(3),$(COVER)/$(1)-$(notdir $(s:.c=)).gcda) > $(COVER)/$(1).txt 2>&1
$(foreach s,$(3),@$(call COVER_GATE,$(notdir $(s)),$(COVER)/$(1).txt)$(nl))
endef
SESSION = -L$(BUILDDIR)/lib/libsession -lsession
# dom0's monitor and libtt, before SESSION on a line that takes them.
MONITOR = -L$(BUILDDIR)/lib/libsession -L$(BUILDDIR)/lib/libtt -lmonitor -ltt
BUS = -L$(BUILDDIR)/lib/libbus -lbus
# swm-ntp's own C (make swm-ntp first): -DCOVER records pledge's
# filter rather than install it, as a child the filter kills writes
# no coverage; the kill rows are the plain build's.
COVER_NTP_FLAGS = -DCOVER -Wno-unused-function $(NTP_CFLAGS) $(NTP_WRAP) \
	-Wl,--wrap=seccomp_install_rules
cover: | $(B)
	rm -rf $(COVER) && mkdir -p $(COVER)
	$(call cover_run,switch,test_net_switch.c,../lib/libsession/net_switch.c \
	    ../lib/libsession/net_rec.c)
	$(call cover_run,bus,test_bus_msg.c,../lib/libbus/bus_msg.c)
	$(call cover_run,safe,test_safe_text.c,../lib/libswm/safe_text.c)
	$(call cover_run,alert,test_alert.c,../lib/libsession/alert.c,, \
	    ../share/man/man7/scrotwmos.7)
	$(call cover_run,guru,test_guru_set.c,../bin/swm-wl/guru_set.c, \
	    ../lib/libsession/alert.c $(COMPAT))
	$(call cover_run,chan,test_mon_sync.c,../lib/libsession/mon_sync.c \
	    ../lib/libsession/net_relay.c,$(SESSION) $(BUS) $(COMPAT))
	$(call cover_run,async,test_mon_async.c,../lib/libsession/mon_async.c, \
	    $(SESSION) $(COMPAT))
	$(call cover_run,gfx,test_mon_gfx.c,../lib/libsession/mon_gfx.c, \
	    $(MONITOR) $(SESSION) $(LIBKEYS) $(BUS) $(COMPAT))
	$(call cover_run,trunk,test_net_trunk.c,../lib/libsession/net_trunk.c, \
	    $(SESSION) $(BUS) $(COMPAT))
	$(call cover_run,time,test_net_time.c,../lib/libsession/net_time.c, \
	    ../lib/libsession/beneath.c,,$(TIME_WRAP))
	$(call cover_run,ntpdns,test_net_dns.c,../lib/libsession/net_ntp.c, \
	    $(SESSION) $(COMPAT))
	$(call cover_run,ntp,test_swm_ntp.c,../bin/swm-ntp/swm_ntp.c \
	    ../bin/swm-ntp/compat.c ../bin/swm-ntp/pledge.c, \
	    $(NTP_OBJ)/v_config.o $(NTP_OBJ)/v_log.o $(NTP_OBJ)/v_imsg.o \
	    $(NTP_OBJ)/v_imsg-buffer.o $(SESSION) $(COMPAT),,$(COVER_NTP_FLAGS))
$(B)/vgpu_client: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ vgpu_client.c
$(B)/vgpu_client: vgpu_client.c vn_cs.h $(MKDEPS) | $(B)
	$(cmd_cc)

# The gfx VM's trunk under KVM (test_vm_trunk.sh): trunk_echo the test
# gfx VM's static /init, trunk_bench its monitor and its clients.
$(B)/trunk_echo: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ trunk_echo.c
$(B)/trunk_echo: trunk_echo.c trunk_answer.h ../vmm/vgpu_trunk.h ../vmm/vgpu_wire.h $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/trunk_bench: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ trunk_bench.c ../vmm/vgfx_trunk.c \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)
$(B)/trunk_bench: trunk_bench.c trunk_answer.h ../vmm/vgfx_trunk.c ../vmm/vgpu_trunk.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# The guest's client in test_vm_gpu.sh's legs 11 and 12, at /bin/sh in
# their initramfs: static, as the guest has no library to load.
$(B)/vm_color_client: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ vm_color_client.c
$(B)/vm_color_client: vm_color_client.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The window's copy against RAM's, as /init in test_vm_gpu.sh (a VM with
# no GPU device maps the window through /dev/mem as fb_open does).
$(B)/win_copy: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ win_copy.c \
		../kernel/fb_cmdline.c
$(B)/win_copy: win_copy.c ../kernel/fb_cmdline.c ../kernel/fb_cmdline.h $(MKDEPS) | $(B)
	$(cmd_cc)

# The probe in a VM's root: dynamic,
# glibc, so it draws with the Mesa the root's loader finds.  Built on
# demand, not by all: it needs the host's EGL and Wayland headers.
$(B)/gl_probe: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ gl_probe.c \
	    $$(pkg-config --cflags --libs wayland-client wayland-egl egl \
	    glesv2) -ldl
$(B)/gl_probe: gl_probe.c $(MKDEPS) | $(B)
	$(cmd_cc)

# Hang blame's guest program: dynamic,
# against the root's glibc, so it draws with the Mesa the root's loader
# finds.  Built on demand, not by all: it needs the host's EGL headers.
$(B)/gpu_hang: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ gpu_hang.c \
	    $$(pkg-config --cflags --libs egl glesv2)
$(B)/gpu_hang: gpu_hang.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The guest's half of test_vm_pci.sh, its /init: static, alone in its
# initramfs.
$(B)/pci_client: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ pci_client.c
$(B)/pci_client: pci_client.c $(MKDEPS) | $(B)
	$(cmd_cc)

# swm-vmm's start with a whole GPU through VFIO, as root on the host
# (regress/vfio_start.sh).
$(B)/vfio_start: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ vfio_start.c
$(B)/vfio_start: vfio_start.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The GPU hand-off probe, as root on the host (regress/gpu_rom_probe.sh).
$(B)/gpu_rom_probe: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ gpu_rom_probe.c ../lib/libdigest/sha256.c
$(B)/gpu_rom_probe: gpu_rom_probe.c ../lib/libdigest/sha256.c \
    ../lib/libdigest/sha256.h $(MKDEPS) | $(B)
	$(cmd_cc)

# The stand-in for dom0 in the copy-out measure (a VM with a whole GPU
# copies its frames into the window): vm_wire_test's hold mode
# with vm_d0.c, which shows the window on the host's Intel GPU.  Built on
# demand, not by all: it needs the host's EGL, GLES2 and GBM.
$(B)/vm_d0: private cmd_cc = $(CC) $(CFLAGS) -DVM_D0 $(LDFLAGS) -o $@ vm_wire_test.c vm_d0.c \
		vm_d0_strip.c \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT) \
		$$(pkg-config --cflags --libs egl glesv2 gbm)
$(B)/vm_d0: vm_wire_test.c vm_d0.c vm_d0_strip.c vm_d0.h $(LIBBUS) \
    $(LIBSESSION) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# The gfx VM's rows, one client: vfio_start.sh's gfxvm and ref modes in
# turn, each cell three times, the first of each pair alternating,
# MEASURE=browsers at 1080p and 4K, into OUTDIR/<mode>-<size>-r<n>; GFX
# dom0's vmm-gfx, REF the reference build, DISK a measure volume
# (measure-volume).  Before each run the box must be quiet: its load
# under LOAD_MAX, waited for up to ten minutes, else the matrix stops.
# As a user with sudo.
LOAD_MAX ?= 1.0
measure-gfxvm: $(B)/vm_d0 $(B)/trunk_bench $(B)/vgfx_fake
	@[ -x "$(GFX)" ] && [ -x "$(REF)" ] && [ -f "$(DISK)" ] && \
	    [ -n "$(OUTDIR)" ] || { echo "measure-gfxvm: GFX= REF= DISK=" \
	    "OUTDIR=" >&2; exit 1; }
	@for res in 1920x1080 3840x2160; do for r in 1 2 3; do \
	    if [ $$((r % 2)) -eq 1 ]; then m="gfxvm ref"; else m="ref gfxvm"; fi; \
	    for mode in $$m; do \
	        w=0; while awk -v m=$(LOAD_MAX) '{ exit !($$1 > m) }' \
	            /proc/loadavg; do \
	            w=$$((w + 1)); [ $$w -le 60 ] || { echo "measure-gfxvm:" \
	                "load $$(cut -d' ' -f1 /proc/loadavg) over $(LOAD_MAX)" \
	                "for ten minutes: stopped" >&2; exit 1; }; \
	            sleep 10; \
	        done; \
	        g=$(GFX); [ $$mode = ref ] && g=$(REF); \
	        sudo -n env MEASURE=browsers WIRE=$$res DISK=$(DISK) GFX=$$g \
	            BUILDDIR=$(BUILDDIR) sh vfio_start.sh $$mode \
	            $(OUTDIR)/$$mode-$$res-r$$r || exit 1; \
	    done; done; done

# The measure's page and settings for a session on the host
# (regress/vfio_start.sh none), as the guest volume has them.
measure-files:
	install -D -m 0644 vm_d0.html $(B)/vm_d0.files/vm_d0.html
	install -D -m 0644 vm_d0.user.js $(B)/vm_d0.files/ff/user.js
	install -D -m 0644 vm_d0.chromium $(B)/vm_d0.files/chromium

# The measure's guest volume: the test page (vm_d0.html), the browsers'
# settings beside it, vm_color_client and gl_probe in the root ROOT, then its
# volume VOL made again from it (make volume).
measure-volume: $(B)/vm_color_client $(B)/gl_probe
	@[ -n "$(ROOT)" ] && [ -n "$(VOL)" ] && [ -f "$(ROOT)/etc/os-release" ] || \
	    { echo "measure-volume: ROOT=<a guest root> VOL=<its volume>" >&2; \
	    exit 1; }
	sudo -n install -D -m 0644 vm_d0.html $(ROOT)/usr/share/vm_d0/vm_d0.html
	sudo -n install -D -m 0644 vm_d0.user.js $(ROOT)/usr/share/vm_d0/ff/user.js
	sudo -n install -D -m 0644 vm_d0.chromium $(ROOT)/usr/share/vm_d0/chromium
	sudo -n install -D -m 0755 $(B)/vm_color_client \
	    $(ROOT)/usr/local/bin/vm_color_client
	sudo -n install -D -m 0755 $(B)/gl_probe $(ROOT)/usr/local/bin/gl_probe
	rm -f $(VOL)
	$(MAKE) -C .. volume ROOTFS=$(abspath $(ROOT)) VOLUME=$(abspath $(VOL)) \
	    VOLUME_SIZE=$${VOLSIZE:-8G}

# What the card probes run as root on the host (regress/ada_hold.sh and
# its callers).
ada-probes: $(B)/vfio_start \
    $(B)/pci_client $(B)/gpu_rom_probe $(B)/vm_wire_test $(B)/vm_d0 \
    $(B)/win_copy

# test_vm_panic.sh's /init: static, alone in its initramfs.
$(B)/panic_client: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ panic_client.c
$(B)/panic_client: panic_client.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The PCI bus's test build and its census (test_vm_pci.sh): the VMM made
# again with VMM_PCI_TEST=1, and with VMM_CENSUS=1 as well, each in a
# tree of its own, so $(BUILDDIR)/vmm/swm-vmm stays the shipped one.
# The VMM's make is the judge of what is stale, so it always runs.
PCITEST = $(abspath $(B))/pcitest
PCICENSUS = $(abspath $(B))/pcicensus
vmm-pcitest:
	cd ../vmm && $(MAKE) BUILDDIR=$(PCITEST) VMM_PCI_TEST=1
	cd ../vmm && $(MAKE) BUILDDIR=$(PCICENSUS) VMM_PCI_TEST=1 VMM_CENSUS=1

# The fake vmm-gfx as a host process (test_vm_gpu.sh, -G nctx): the VMM's
# -R peer, its capset queued, every message read and answered.
$(B)/vgfx_fake: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -DVGFX_FAKE_MAIN -o $@ vgfx_fake.c
$(B)/vgfx_fake: vgfx_fake.c vgfx_fake.h ../vmm/vgpu_wire.h ../vmm/virtio_mmio.h $(MKDEPS) | $(B)
	$(cmd_cc)

# The same, static: the gfx VM's test /vmm-gfx (test_vm_gfxvm.sh), alone
# in an initramfs appended to the gfxvm blob.
$(B)/vgfx_fake_static: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -static -DVGFX_FAKE_MAIN -o $@ vgfx_fake.c
$(B)/vgfx_fake_static: vgfx_fake.c vgfx_fake.h ../vmm/vgpu_wire.h ../vmm/virtio_mmio.h $(MKDEPS) | $(B)
	$(cmd_cc)

# Host end of the wire: connects to qemu's chardev, or launches swm-vmm
# as a session through the none driver.
# With the screen's dom0 (-S, screen_d0.c): dom0's own import and frame
# channel ends (wl_import.c, wl_fchan.c), and a buffer of the host's GPU.
$(B)/vm_wire_test: private cmd_cc = $(CC) $(CFLAGS) -DSCREEN_D0 $$(pkg-config --cflags gbm libdrm) \
		$(LDFLAGS) -o $@ vm_wire_test.c screen_d0.c \
		../bin/swm-wl/wl_import.c ../bin/swm-wl/wl_fchan.c \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT) \
		$$(pkg-config --libs gbm libdrm)
$(B)/vm_wire_test: vm_wire_test.c screen_d0.c screen_d0.h \
    ../bin/swm-wl/wl_import.c ../bin/swm-wl/wl_fchan.c $(LIBBUS) \
    $(LIBSESSION) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# GBM: the test plays a dom0 that gives its buffers (dmabuf_given).
$(B)/test_e2e: $(LIBBUS) $(LIBCOMPAT) $(BUILDDIR)/bin/scrotwmd/scrotwmd \
    $(B)/wl_test_client $(B)/egl_release.so
$(B)/test_e2e: private CFLAGS += $$(pkg-config --cflags gbm)
$(B)/test_e2e: private LDLIBS += $$(pkg-config --libs gbm)

# The copy leg preloads it into scrotwmd to count its GL context releases.
$(B)/egl_release.so: private cmd_cc = $(CC) $(CFLAGS) -fPIC -shared $(LDFLAGS) -o $@ egl_release.c -ldl
$(B)/egl_release.so: egl_release.c $(MKDEPS) | $(B)
	$(cmd_cc)

# Wayland test client — requires wayland-client and wayland-scanner.
WP_DIR := $(shell pkg-config --variable=pkgdatadir wayland-protocols 2>/dev/null)
ifeq ($(WP_DIR),)
WP_DIR = /usr/share/wayland-protocols
endif
$(B)/xdg-shell-protocol.h: $(WP_DIR)/stable/xdg-shell/xdg-shell.xml | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/xdg-shell-protocol.c: $(WP_DIR)/stable/xdg-shell/xdg-shell.xml | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

PRIMARY_PROTO_XML = $(WP_DIR)/unstable/primary-selection/primary-selection-unstable-v1.xml
$(B)/primary-selection-protocol.h: $(PRIMARY_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/primary-selection-protocol.c: $(PRIMARY_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

# cursor-shape-v1 names zwp_tablet_tool_v2: its code links tablet-v2's.
SHAPE_PROTO_XML = $(WP_DIR)/staging/cursor-shape/cursor-shape-v1.xml
TABLET_PROTO_XML = $(WP_DIR)/stable/tablet/tablet-v2.xml
$(B)/cursor-shape-v1-protocol.h: $(SHAPE_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/cursor-shape-v1-protocol.c: $(SHAPE_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

$(B)/tablet-v2-protocol.c: $(TABLET_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

LAYER_PROTO_XML = ../bin/swm-wl/wlr-layer-shell-unstable-v1.xml
ACTIVATION_PROTO_XML = $(WP_DIR)/staging/xdg-activation/xdg-activation-v1.xml
DECORATION_PROTO_XML = $(WP_DIR)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml

LOCK_PROTO_XML = $(WP_DIR)/staging/ext-session-lock/ext-session-lock-v1.xml

$(B)/ext-session-lock-v1-client.h: $(LOCK_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/ext-session-lock-v1-protocol.c: $(LOCK_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

$(B)/wl_lock_client: private cmd_cc = $(CC) $(CFLAGS) -I$(B) -o $@ wl_lock_client.c 		$(B)/ext-session-lock-v1-protocol.c -lwayland-client
$(B)/wl_lock_client: wl_lock_client.c $(B)/ext-session-lock-v1-client.h     $(B)/ext-session-lock-v1-protocol.c $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/wlr-layer-shell-unstable-v1-client.h: $(LAYER_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/wlr-layer-shell-unstable-v1-protocol.c: $(LAYER_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

$(B)/xdg-activation-v1-client.h: $(ACTIVATION_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/xdg-activation-v1-protocol.c: $(ACTIVATION_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

$(B)/xdg-decoration-unstable-v1-client.h: $(DECORATION_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/xdg-decoration-unstable-v1-protocol.c: $(DECORATION_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

$(B)/wl_test_client: private cmd_cc = $(CC) -Wall -Wextra -Werror $(WL_CFLAGS) -I$(B) -o $@ wl_test_client.c \
		$(B)/xdg-shell-protocol.c $(B)/wlr-layer-shell-unstable-v1-protocol.c \
		$(B)/xdg-activation-v1-protocol.c \
		$(B)/xdg-decoration-unstable-v1-protocol.c $(WL_LIBS)
$(B)/wl_test_client: wl_test_client.c $(B)/xdg-shell-protocol.h $(B)/xdg-shell-protocol.c \
    $(B)/wlr-layer-shell-unstable-v1-client.h $(B)/wlr-layer-shell-unstable-v1-protocol.c \
    $(B)/xdg-activation-v1-client.h $(B)/xdg-activation-v1-protocol.c \
    $(B)/xdg-decoration-unstable-v1-client.h $(B)/xdg-decoration-unstable-v1-protocol.c $(MKDEPS) | $(B)
	$(cmd_cc)

$(B)/wl_globals: private cmd_cc = $(CC) -Wall -Wextra -Werror $(WL_CFLAGS) -o $@ wl_globals.c $(WL_LIBS)
$(B)/wl_globals: wl_globals.c $(MKDEPS) | $(B)
	$(cmd_cc)

# X11 twin of wl_test_client, for swm-x11 e2e tests.
$(B)/x11_test_client: private cmd_cc = $(CC) -Wall -Wextra -Werror -o $@ x11_test_client.c \
		$(shell pkg-config --cflags --libs xcb)
$(B)/x11_test_client: x11_test_client.c $(MKDEPS) | $(B)
	$(cmd_cc)

# Scriptable Wayland test instrument: checkerboard rendering with
# corner markers, keystroke echo, size reporting, command-driven
# transients — replaces real apps in WM tests.
$(B)/wl_testapp: private cmd_cc = $(CC) -Wall -Wextra -Werror $(WL_CFLAGS) \
		$(shell pkg-config --cflags xkbcommon) -I.. -I$(B) \
		-o $@ wl_testapp.c $(B)/xdg-shell-protocol.c \
		$(B)/primary-selection-protocol.c \
		$(B)/cursor-shape-v1-protocol.c $(B)/tablet-v2-protocol.c \
		$(WL_LIBS) $(shell pkg-config --libs xkbcommon) $(COMPAT)
$(B)/wl_testapp: wl_testapp.c $(B)/xdg-shell-protocol.h \
    $(B)/xdg-shell-protocol.c $(B)/primary-selection-protocol.h \
    $(B)/primary-selection-protocol.c $(B)/cursor-shape-v1-protocol.h \
    $(B)/cursor-shape-v1-protocol.c $(B)/tablet-v2-protocol.c \
    $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

# A keyboard a test holds and types on when it says so.
VKBD_PROTO_XML = virtual-keyboard-unstable-v1.xml

$(B)/virtual-keyboard-unstable-v1-client.h: $(VKBD_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/virtual-keyboard-unstable-v1-protocol.c: $(VKBD_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

$(B)/wl_vkbd: private cmd_cc = $(CC) $(CFLAGS) $(WL_CFLAGS) $(shell pkg-config --cflags xkbcommon) \
		-I$(B) -o $@ wl_vkbd.c \
		$(B)/virtual-keyboard-unstable-v1-protocol.c \
		$(WL_LIBS) $(shell pkg-config --libs xkbcommon)
$(B)/wl_vkbd: wl_vkbd.c $(B)/virtual-keyboard-unstable-v1-client.h \
    $(B)/virtual-keyboard-unstable-v1-protocol.c $(MKDEPS) | $(B)
	$(cmd_cc)

# A pointer button a test holds down while it says so.
VPTR_PROTO_XML = wlr-virtual-pointer-unstable-v1.xml

$(B)/wlr-virtual-pointer-unstable-v1-client.h: $(VPTR_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/wlr-virtual-pointer-unstable-v1-protocol.c: $(VPTR_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

$(B)/wl_vptr: private cmd_cc = $(CC) $(CFLAGS) $(WL_CFLAGS) \
		-I$(B) -o $@ wl_vptr.c \
		$(B)/wlr-virtual-pointer-unstable-v1-protocol.c $(WL_LIBS)
$(B)/wl_vptr: wl_vptr.c $(B)/wlr-virtual-pointer-unstable-v1-client.h \
    $(B)/wlr-virtual-pointer-unstable-v1-protocol.c $(MKDEPS) | $(B)
	$(cmd_cc)

# Screenshot region analyzer for compositor rendering tests.
$(B)/ppm_region: private cmd_cc = $(CC) $(CFLAGS) -o $@ ppm_region.c
$(B)/ppm_region: ppm_region.c $(MKDEPS) | $(B)
	$(cmd_cc)

# The guru's band, drawn by the real swm-wl, read back by ppm_region.
$(B)/test_guru_band: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_guru_band.c $(COMPAT)
$(B)/test_guru_band: test_guru_band.c $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)

$(B):
	mkdir -p $@

# Each suite a stamp target of its own ($(OK)/<suite>): a suite whose
# inputs did not change since it passed is not run again, and a run that
# stops at a failure starts there next time.  A C test's inputs are its
# binary (make knows its sources) and the files it reads; a script's are
# itself, every file the build made (BUILD_TREE) and every tracked file
# (SRC_TREE), since a script reads whatever it likes.  The suites run one
# at a time, in this order.  make -C regress check-clean forgets every
# pass.
OK = $(B)/ok
$(OK):
	mkdir -p $@
# The build's files, and the tracked tree with its changes, its docs
# aside (no test reads one): stamps rewritten only when they change.
BUILD_TREE = $(OK)/.build-tree
SRC_TREE = $(OK)/.src-tree
TREE_FILES = find $(BUILDDIR) -type f ! -path '$(OK)/*' ! -path '$(B)/cover/*' \
	! -path '$(B)/fuzz_check/*' -printf '%P %T@\n' | sort
SRC_FILES = { git -C .. ls-files -s -- $(NO_DOCS); \
	git -C .. diff --no-ext-diff HEAD -- $(NO_DOCS); }
NO_DOCS = ':!*.md' ':!doc/*.html'
$(BUILD_TREE): suite-trees | $(OK)
	@$(TREE_FILES) | sha256sum | cmp -s - $@ 2>/dev/null || \
	    { $(TREE_FILES) | sha256sum > $@; }
$(SRC_TREE): suite-trees | $(OK)
	@$(SRC_FILES) | sha256sum | cmp -s - $@ 2>/dev/null || \
	    { $(SRC_FILES) | sha256sum > $@; }
suite-trees:
# TOOLS_ONLY=1, the top Makefile's regress-tools: the goals' tools made
# and no test run, so the suites' own makes, at once, find them made.  A
# test runs in a goal's recipe (check, check-*, fuzz-check) or a stamp's
# in $(OK): their shell is true, and theirs alone (private).
ifdef TOOLS_ONLY
check check-% fuzz-check $(OK)/%: private SHELL = true
endif
X86_OKS = $(patsubst $(B)/%,$(OK)/%,$(X86_TESTS))
$(X86_OKS): $(OK)/%: $(B)/% | $(OK)
	@echo "=== Running $(B)/$* ==="
	@$<
	@echo ""
	@touch $@
SUITES = test_tally \
	test_e2elib \
	test_tm_skips \
	test_dom0_payload \
	test_kconfig \
	test_live_firmware \
	test_conf_man \
	test_libswm \
	test_safe_text \
	test_alert \
	test_mon_hang \
	test_mon_scrub \
	test_mon_warm \
	test_gpu_rom \
	test_frame_copy \
	test_chromium_flags \
	test_spawn_cmd \
	test_web_listen \
	test_chromium_lock \
	test_vm_d0 \
	test_gpu_cfg \
	test_fbuf \
	test_vm_frames \
	test_frame_give \
	test_stop_order \
	test_screen_draw \
	test_wl_scene \
	test_wl_screen \
	test_screen \
	test_guest_frame \
	test_guest_gpu \
	test_guest_fb \
	test_guest_mesa \
	test_guest_nvver \
	test_guru_set \
	test_conflex \
	test_answer \
	test_plan \
	test_disk \
	test_execute \
	test_vm_conf \
	test_vm_nic \
	test_vm_addr \
	test_vm_top \
	test_vm_deps \
	test_vm_image_fedora \
	test_vm_build \
	test_vm_range \
	test_ct \
	test_vm_ns \
	test_vm_seed_fedora \
	test_vm_image_openbsd \
	test_vm_seed_openbsd \
	test_vm_autostart \
	test_vm_image_void \
	test_install_guard \
	test_release_sign \
	test_signer \
	test_media_manifest \
	test_world_repo \
	test_xbps_order \
	test_media_done \
	test_media_wifi \
	test_media_ask \
	test_plan_gen \
	test_prompts \
	test_byol_conf \
	test_commits \
	test_byol_vmnat_fill \
	test_release_stamp \
	test_kernel_key \
	test_dep_names \
	test_agent_deps \
	test_keys \
	test_keys_place \
	test_tpm2 \
	test_firmware \
	test_home_keys \
	test_ping_range \
	test_kcfg_loader \
	test_kcfg_lockdown \
	test_kernel_patches \
	test_fork_sites \
	test_panel_menu \
	test_bus_msg \
	test_bus_conn \
	test_wl_log \
	test_session \
	test_driver \
	test_helper_wire \
	test_net_tap \
	test_net_nat \
	test_net_dns \
	test_net_time \
	test_swap_part \
	test_swm_ntp \
	test_net_switch \
	test_net_trunk \
	test_mon_sync \
	test_mon_async \
	test_mon_gfx \
	test_dom0_floor \
	test_mon_gfxvm \
	test_mon_screen \
	test_mon_log \
	test_mon_netfw \
	test_net_wifi \
	test_mon_wifi \
	test_gpu_top \
	test_mon_points \
	test_panel_gate \
	test_f11_screen \
	test_f2_engine \
	test_fscreen \
	test_f6_io \
	test_f7_detail \
	test_f9_table \
	test_wl_answer \
	test_dev_agent \
	test_nl_redirect \
	test_uplink_bench \
	test_mon_tm \
	test_qz \
	test_libtt \
	test_mon_place_wire \
	test_backup_place \
	test_backup_wire \
	test_net_dhcp \
	test_dhcp_flags \
	test_dmcrypt \
	test_dom0_paths \
	test_monitor_keys \
	test_provision \
	test_appliance \
	test_appliance_release \
	test_shm_alloc \
	test_gkms \
	test_isolation \
	test_virtqueue \
	test_vgpu \
	test_vgfx \
	test_vgfx_i915 \
	test_vgfx_vkr \
	test_vgfx_vkr_gfxvm \
	test_vcon \
	test_vblk \
	test_vballoon \
	test_vnet \
	test_vgfx_trunk \
	test_gfxvm_agent \
	test_gfxvm_map \
	test_vfs_fuse \
	test_virtio_fs \
	test_acpi \
	test_pci \
	test_vmm_args \
	test_vfio_l2 \
	test_vrng \
	test_vmm_serial \
	test_sha256 \
	test_seccomp \
	test_vmm_brk \
	test_fb_cmdline \
	test_resolv \
	test_count \
	test_modules \
	test_osrelease \
	test_keys_layout \
	test_guestrd \
	test_rootfs
OKS = $(addprefix $(OK)/,$(SUITES)) $(X86_OKS) $(OK)/cover

$(OK)/test_tally: test_tally.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running test_tally ==="
	@sh test_tally.sh
	@echo ""
	@touch $@

# Time travel suites' skips, the tally's: run as this user, and on
# a tmpfs where there is no reflink.
$(OK)/test_tm_skips: test_tm_skips.sh tally.sh $(B)/test_mon_place $(B)/test_backup_vm $(B)/test_place_tool $(B)/test_points_root $(B)/test_libtt_root $(B)/test_months $(B)/test_backup_place | $(OK)
	@echo "=== Running test_tm_skips ==="
	@sh test_tm_skips.sh $(B)
	@echo ""
	@touch $@

$(OK)/test_e2elib: $(B)/test_e2elib $(BUILD_TREE) | $(OK)
	@echo "=== Running the e2e library (the C tally, the log, /proc, the spawn, the sweep) ==="
	@FAIL_ON_SKIP= $(B)/test_e2elib
	@echo ""
	@touch $@

$(OK)/test_kconfig: test_kconfig.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running kernel config read-back tests ==="
	@sh test_kconfig.sh
	@echo ""
	@touch $@

$(OK)/test_live_firmware: test_live_firmware.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running stick firmware tests ==="
	@sh test_live_firmware.sh
	@echo ""
	@touch $@

$(OK)/test_dom0_payload: test_dom0_payload.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running dom0 payload (three programs) tests ==="
	@sh test_dom0_payload.sh $$(ls -t $(BUILDDIR)/pkg/scrotwmos-*.x86_64-musl.xbps 2>/dev/null | head -1)
	@echo ""
	@touch $@

$(OK)/test_conf_man: test_conf_man.sh ../lib/libswm/config.c \
    ../lib/libswm/scrotwmos.conf.5 $(B)/conf_check | $(OK)
	@echo "=== Running scrotwmos.conf(5) keyword tests ==="
	@BUILDDIR=$(BUILDDIR) sh test_conf_man.sh
	@echo ""
	@touch $@

$(OK)/test_libswm: $(B)/test_libswm | $(OK)
	@echo "=== Running libswm unit tests ==="
	@$(B)/test_libswm
	@echo ""
	@touch $@

$(OK)/test_safe_text: $(B)/test_safe_text | $(OK)
	@echo "=== Running safe_text (the sanitiser) unit tests ==="
	@$(B)/test_safe_text
	@echo ""
	@touch $@

$(OK)/test_alert: $(B)/test_alert ../share/man/man7/scrotwmos.7 | $(OK)
	@echo "=== Running the dom0 alert codes tests ==="
	@$(B)/test_alert ../share/man/man7/scrotwmos.7
	@echo ""
	@touch $@

$(OK)/test_gpu_rom: $(B)/test_gpu_rom ../lib/libsession/gpu_rom.c | $(OK)
	@echo "=== Running a held GPU's ROM record ==="
	@$(B)/test_gpu_rom ../lib/libsession/gpu_rom.c
	@echo ""
	@touch $@

$(OK)/test_mon_scrub: $(B)/test_mon_scrub | $(OK)
	@echo "=== Running the monitor's GPU hand-off: its cycle ==="
	@$(B)/test_mon_scrub
	@echo ""
	@touch $@

$(OK)/test_mon_warm: $(B)/test_mon_warm | $(OK)
	@echo "=== Running the VMs' blobs warmed ==="
	@$(B)/test_mon_warm
	@echo ""
	@touch $@

$(OK)/test_mon_hang: $(B)/test_mon_hang $(wildcard mon_hang/*.kmsg) | $(OK)
	@echo "=== Running GPU hang blame's parser and join tests ==="
	@$(B)/test_mon_hang
	@echo ""
	@touch $@

$(OK)/test_frame_copy: $(B)/test_frame_copy | $(OK)
	@echo "=== Running copy mode's read that never waits (fake GL) ==="
	@$(B)/test_frame_copy
	@echo ""
	@touch $@

$(OK)/test_chromium_flags: $(B)/test_chromium_flags | $(OK)
	@echo "=== Running the root's Chromium flags' shape ==="
	@$(B)/test_chromium_flags
	@echo ""
	@touch $@

$(OK)/test_spawn_cmd: $(B)/test_spawn_cmd | $(OK)
	@echo "=== Running a spawn's command, exec'd when simple ==="
	@$(B)/test_spawn_cmd
	@echo ""
	@touch $@

$(OK)/test_web_listen: $(B)/test_web_listen $(BUILDDIR)/bin/swm-web/swm-web | $(OK)
	@echo "=== Running swm-web's listen socket and origin tests ==="
	@$(B)/test_web_listen $(BUILDDIR)/bin/swm-web/swm-web
	@echo ""
	@touch $@

$(OK)/test_chromium_lock: $(B)/test_chromium_lock | $(OK)
	@echo "=== Running the profile's stale lock, on a fake home ==="
	@$(B)/test_chromium_lock
	@echo ""
	@touch $@

$(OK)/test_fbuf: $(B)/test_fbuf | $(OK)
	@echo "=== Running dom0's frame buffer tests (checks, rate, states) ==="
	@$(B)/test_fbuf
	@echo ""
	@touch $@

$(OK)/test_vm_frames: $(B)/test_vm_frames | $(OK)
	@echo "=== Running dom0's end of a VM's frame channel tests ==="
	@$(B)/test_vm_frames
	@echo ""
	@touch $@

$(OK)/test_frame_give: $(B)/test_frame_give | $(OK)
	@echo "=== Running the buffers dom0 gives tests (scrotwmd's store) ==="
	@$(B)/test_frame_give
	@echo ""
	@touch $@

$(OK)/test_stop_order: $(B)/test_stop_order | $(OK)
	@echo "=== Running a session's stop in order (SIGHUP, SIGTERM, SIGKILL) ==="
	@$(B)/test_stop_order
	@echo ""
	@touch $@

$(OK)/test_guest_frame: $(B)/test_guest_frame | $(OK)
	@echo "=== Running a VM's frames as dma-bufs tests (scrotwmd's sender) ==="
	@$(B)/test_guest_frame
	@echo ""
	@touch $@

$(OK)/test_guest_fb: $(B)/test_guest_fb | $(OK)
	@echo "=== Running which card0 takes PID 1's frames (fake DRM) ==="
	@$(B)/test_guest_fb
	@echo ""
	@touch $@

$(OK)/test_vm_d0: $(B)/test_vm_d0 | $(OK)
	@echo "=== Running the stand-in for dom0: strips and counts ==="
	@$(B)/test_vm_d0
	@echo ""
	@touch $@

$(OK)/test_guest_gpu: $(B)/test_guest_gpu | $(OK)
	@echo "=== Running a VM's GPU path and render node tests (scrotwmd, its PID 1) ==="
	@$(B)/test_guest_gpu
	@echo ""
	@touch $@

$(OK)/test_guest_mesa: $(B)/test_guest_mesa | $(OK)
	@echo "=== Running the guest Mesa tests (scrotwmd's PID 1) ==="
	@$(B)/test_guest_mesa
	@echo ""
	@touch $@

$(OK)/test_guest_nvver: $(B)/test_guest_nvver | $(OK)
	@echo "=== Running the NVIDIA stack tests (scrotwmd's PID 1) ==="
	@$(B)/test_guest_nvver
	@echo ""
	@touch $@

$(OK)/test_gpu_cfg: $(B)/test_gpu_cfg | $(OK)
	@echo "=== Running the gate's config reader tests ==="
	@$(B)/test_gpu_cfg
	@echo ""
	@touch $@


$(OK)/test_guru_set: $(B)/test_guru_set | $(OK)
	@echo "=== Running the guru's set (what waits to be shown) ==="
	@$(B)/test_guru_set
	@echo ""
	@touch $@

$(OK)/test_conflex: $(B)/test_conflex | $(OK)
	@echo "=== Running conflex (config lexer) unit tests ==="
	@$(B)/test_conflex
	@echo ""
	@touch $@

$(OK)/test_answer: $(B)/test_answer | $(OK)
	@echo "=== Running install answer-file parser tests ==="
	@$(B)/test_answer
	@echo ""
	@touch $@

$(OK)/test_plan: $(B)/test_plan | $(OK)
	@echo "=== Running install plan tests ==="
	@$(B)/test_plan
	@echo ""
	@touch $@

$(OK)/test_disk: $(B)/test_disk | $(OK)
	@echo "=== Running install disk-selection tests ==="
	@$(B)/test_disk
	@echo ""
	@touch $@

$(OK)/test_execute: $(B)/test_execute | $(OK)
	@echo "=== Running install plan-executor tests ==="
	@$(B)/test_execute
	@echo ""
	@touch $@

$(OK)/test_vm_conf: $(B)/test_vm_conf | $(OK)
	@echo "=== Running swmtool vm's readers (a VM's YAML, QMP's lines) ==="
	@$(B)/test_vm_conf
	@echo ""
	@touch $@

$(OK)/test_vm_nic: $(B)/test_vm_nic | $(OK)
	@echo "=== Running a VM's NICs (-n, the YAML, a bridge's address, the seed) ==="
	@$(B)/test_vm_nic
	@echo ""
	@touch $@

$(OK)/test_vm_image_fedora: $(B)/test_vm_image_fedora | $(OK)
	@echo "=== Running swmtool vm image build fedora-45's pieces (kickstart, HTTP, CHECKSUM) ==="
	@$(B)/test_vm_image_fedora
	@echo ""
	@touch $@

$(OK)/test_vm_build: $(B)/test_vm_build | $(OK)
	@echo "=== Running swmtool vm image build's hand-back (vmb_build: no link followed) ==="
	@$(B)/test_vm_build
	@echo ""
	@touch $@

# swmtool vm image build fedora-45 for real, a clone booted with a seed:
# opt-in, SWM_VM_IMAGE_LIVE=1 (the network, KVM, about 2 GB); in no suite.
check-vm-image-fedora-live: $(BUILDDIR)/installer/swmtool
	@sh test_vm_image_fedora_live.sh $(BUILDDIR)/installer/swmtool
.PHONY: check-vm-image-fedora-live

# The Fedora image's first-boot script (installer/vm_image_fedora/
# swmseed.sh) on a sandbox root, its commands fakes; a seed made by
# mtools, when there.
$(OK)/test_vm_seed_fedora: test_vm_seed_fedora.sh tally.sh \
    ../installer/vm_image_fedora/swmseed.sh | $(OK)
	@echo "=== Running the Fedora image's first-boot script (sandbox root, seed) ==="
	@sh test_vm_seed_fedora.sh ../installer/vm_image_fedora/swmseed.sh
	@echo ""
	@touch $@

$(OK)/test_vm_image_openbsd: $(B)/test_vm_image_openbsd | $(OK)
	@echo "=== Running swmtool vm image build openbsd-8.0's pieces (answers, ISO, SHA256.sig, prompt, tree) ==="
	@$(B)/test_vm_image_openbsd
	@echo ""
	@touch $@

# swmtool vm image build openbsd-8.0 for real, two clones booted with
# seeds under UEFI: opt-in, SWM_VM_IMAGE_LIVE=1 (the network, KVM, about
# 700 MB); in no suite.
check-vm-image-openbsd-live: $(BUILDDIR)/installer/swmtool
	@sh test_vm_image_openbsd_live.sh $(BUILDDIR)/installer/swmtool
.PHONY: check-vm-image-openbsd-live

# Each package set against the mirror, as the install resolves it: the
# network, nothing installed; CI's, in no suite.
$(B)/pkgsets: pkgsets.c ../installer/answer.c ../lib/libswm/conflex.c \
    ../lib/libcompat/fparseln.c ../lib/libsession/points_hour.c \
    ../lib/libkeys/keys_layout.c \
    ../installer/install.h \
    ../lib/libswm/conflex.h ../lib/libcompat/fparseln.h $(MKDEPS) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)
check-pkgsets-live: test_pkgsets_live.sh tally.sh $(B)/pkgsets \
    $(BUILDDIR)/installer/swmtool
	@sh test_pkgsets_live.sh $(BUILDDIR)/installer/swmtool $(B)/pkgsets
.PHONY: check-pkgsets-live

# vmfull0 with real guests, a void, a fedora-45 and an openbsd-8.0 VM
# on it and a void one on lan0 too, in namespaces of its own: opt-in,
# SWM_VM_IMAGE_LIVE=1, root (the network for its builds, KVM;
# SWM_VMNAT_IMAGES: built images, no build); in no suite.
check-vmnat-live: test_vmnat_live.sh tally.sh wait.sh \
    $(BUILDDIR)/installer/swmtool \
    $(B)/nat_ensure $(B)/dhcp_serve $(B)/dns_serve $(B)/vga_text
	@sh test_vmnat_live.sh $(B)
.PHONY: check-vmnat-live

# The OpenBSD image's seed script (installer/vm_image_openbsd/
# swmseed-openbsd.sh) on a sandbox root, its commands fakes.
$(OK)/test_vm_seed_openbsd: test_vm_seed_openbsd.sh tally.sh \
    ../installer/vm_image_openbsd/swmseed-openbsd.sh | $(OK)
	@echo "=== Running the OpenBSD image's seed script (sandbox root, seed) ==="
	@sh test_vm_seed_openbsd.sh ../installer/vm_image_openbsd/swmseed-openbsd.sh
	@echo ""
	@touch $@

$(OK)/test_vm_addr: $(B)/test_vm_addr | $(OK)
	@echo "=== Running swmtool vm list's MAC and address (YAML, neighbour messages) ==="
	@$(B)/test_vm_addr
	@echo ""
	@touch $@

$(OK)/test_vm_deps: $(B)/test_vm_deps | $(OK)
	@echo "=== Running swmtool vm's host check (root, programs, packages, dirs) ==="
	@$(B)/test_vm_deps
	@echo ""
	@touch $@

$(OK)/test_vm_range: $(B)/test_vm_range | $(OK)
	@echo "=== Running swmtool vm's build range (subuid, subgid: scan, fill, refusal) ==="
	@$(B)/test_vm_range
	@echo ""
	@touch $@

$(OK)/test_ct: $(B)/test_ct | $(OK)
	@echo "=== Running swmtool ct with no privilege (YAML, range, service, args) ==="
	@$(B)/test_ct
	@echo ""
	@touch $@

$(OK)/test_vm_ns: $(B)/test_vm_ns | $(OK)
	@echo "=== Running swmtool vm's build range for real (maps, ids, no tty, Landlock, no map) ==="
	@$(B)/test_vm_ns
	@echo ""
	@touch $@

$(OK)/test_vm_top: $(B)/test_vm_top test_vm_top.blockstats test_vm_top.screen | $(OK)
	@echo "=== Running swmtool vm top's numbers and screen (fake /proc, blockstats, taps) ==="
	@$(B)/test_vm_top
	@echo ""
	@touch $@

# swmtool vm list's boot column and a vmfull0 VM's address: services laid
# by hand, list read, in a user, mount and net namespace of its own.
$(OK)/test_vm_autostart: test_vm_autostart.sh tally.sh \
    $(BUILDDIR)/installer/swmtool | $(OK)
	@echo "=== Running swmtool vm list's boot column and vmfull0 address ==="
	@sh test_vm_autostart.sh $(BUILDDIR)/installer/swmtool
	@echo ""
	@touch $@

# swmtool vm image build void offline: a local repo of stand-ins, the
# image read back without a mount, its swmseed on a sandbox root.
$(OK)/test_vm_image_void: test_vm_image_void.sh tally.sh \
    $(BUILDDIR)/installer/swmtool $(B)/vm_seed | $(OK)
	@echo "=== Running swmtool vm image build void (a local repo, swmseed) ==="
	@sh test_vm_image_void.sh $(BUILDDIR)/installer/swmtool $(B)/vm_seed
	@echo ""
	@touch $@

# The same for real, opt-in: the Void mirror, booted under KVM with a
# seed (make -C regress vm-image-void-live; the network and /dev/kvm).
vm-image-void-live: test_vm_image_void_live.sh tally.sh \
    $(BUILDDIR)/installer/swmtool $(B)/vm_seed $(B)/qmp
	@SWM_VM_IMAGE_LIVE=1 sh test_vm_image_void_live.sh \
	    $(BUILDDIR)/installer/swmtool $(B)/vm_seed $(B)/qmp
.PHONY: vm-image-void-live

$(OK)/test_install_guard: test_install_guard.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running install guard test (through the binary) ==="
	@sh test_install_guard.sh
	@echo ""
	@touch $@

$(OK)/test_release_sign: test_release_sign.sh $(BUILD_TREE) $(SRC_TREE) | $(OK) \
    swmtool-test
	@echo "=== Running release sign test (through the binary) ==="
	@sh test_release_sign.sh $(B)/swmtool-test
	@echo ""
	@touch $@

$(OK)/test_media_manifest: test_media_manifest.sh ../Makefile \
    ../lib/libkeys/release.mk $(SRC_TREE) | $(OK)
	@echo "=== Running the media manifest test (its make rules, the TEST key) ==="
	@sh test_media_manifest.sh
	@echo ""
	@touch $@

$(OK)/test_signer: test_signer.sh ../release/signer.sh ../Makefile \
    $(BUILD_TREE) $(SRC_TREE) | $(OK) swmtool-test
	@echo "=== Running the signer test (SCROTWMOS_SIGNER, release/signer.sh) ==="
	@sh test_signer.sh $(B)/swmtool-test
	@echo ""
	@touch $@

$(OK)/test_world_repo: test_world_repo.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running the worlds' repo test (real xbps, the agent an update) ==="
	@sh test_world_repo.sh
	@echo ""
	@touch $@

$(OK)/test_xbps_order: test_xbps_order.sh tally.sh | $(OK)
	@echo "=== Running update's xbps order test (real xbps, a local repo) ==="
	@sh test_xbps_order.sh
	@echo ""
	@touch $@

$(OK)/test_prompts: test_prompts.sh tally.sh $(B)/prompt_drive \
    $(B)/swmtool-test | $(OK)
	@echo "=== Running swmtool prompts test (pty: echo, Ctrl-C) ==="
	@sh test_prompts.sh $(B) $(B)/swmtool-test
	@echo ""
	@touch $@

$(OK)/test_media_done: $(B)/test_media_done | $(OK)
	@echo "=== Running media-init Done test (reboot, shell, shutdown) ==="
	@$(B)/test_media_done
	@echo ""
	@touch $@

$(OK)/test_media_wifi: test_media_wifi.sh tally.sh \
    ../scripts/appliance/media-init | $(OK)
	@echo "=== Running media-init Wi-Fi join test (scan, join, timed) ==="
	@sh test_media_wifi.sh
	@echo ""
	@touch $@

$(OK)/test_media_ask: test_media_ask.sh tally.sh \
    ../scripts/appliance/media-init | $(OK)
	@echo "=== Running media-init questions test (menus, erase, layout) ==="
	@sh test_media_ask.sh
	@echo ""
	@touch $@

$(OK)/test_dep_names: test_dep_names.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running the dependency file names test (BUILDDIR, -MMD) ==="
	@sh test_dep_names.sh
	@echo ""
	@touch $@

$(OK)/test_agent_deps: test_agent_deps.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running the agents' dependencies test (-MMD, the prefix) ==="
	@sh test_agent_deps.sh
	@echo ""
	@touch $@

$(OK)/test_plan_gen: test_plan_gen.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running install wizard test (scripted answers, fixture disk) ==="
	@sh test_plan_gen.sh
	@echo ""
	@touch $@

# byol's config on an update: as written, edited, no record (a plain
# directory, as the user).
$(OK)/test_byol_conf: test_byol_conf.sh byol_root.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running byol's config update test ==="
	@sh test_byol_conf.sh
	@echo ""
	@touch $@

# Commit subjects: check-commits takes the good ones and names the bad.
$(OK)/test_commits: test_commits.sh ../mk/commits.mk | $(OK)
	@echo "=== Running the commit subject test ==="
	@sh test_commits.sh
	@echo ""
	@touch $@

# byol's NAT bridge's files (fill byol-vmnat): its service, bridge.conf's old
# lines out, twice the same (a plain directory, as the user).
$(OK)/test_byol_vmnat_fill: test_byol_vmnat_fill.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running byol's NAT bridge's files (fill byol-vmnat) ==="
	@sh test_byol_vmnat_fill.sh
	@echo ""
	@touch $@

$(OK)/test_release_stamp: test_release_stamp.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running release key stamp test (a key change rebuilds) ==="
	@sh test_release_stamp.sh
	@echo ""
	@touch $@

$(OK)/test_kernel_key: test_kernel_key.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running the kernel key test (RELEASE_KEY's, signed only with it) ==="
	@sh test_kernel_key.sh
	@echo ""
	@touch $@

# The TPM's commands: all of them against an swtpm of the test's own
# (tpm2_swtpm.sh), or TPM2_DEV's (/dev/tpmrm0, as root); with neither,
# their offline half alone.
$(OK)/test_tpm2: $(B)/test_tpm2 tpm2_swtpm.sh | $(OK)
	@echo "=== Running TPM 2.0 command tests ==="
	@sh tpm2_swtpm.sh $(B)/test_tpm2
	@echo ""
	@touch $@

$(OK)/test_keys: $(B)/test_keys $(wildcard signify/*) | $(OK)
	@echo "=== Running keys.wrap boot-crypto tests ==="
	@$(B)/test_keys
	@echo ""
	@touch $@

# The table against the keymaps' compile: make release (the Makefile).
$(OK)/test_keys_layout: $(B)/test_keys_layout | $(OK)
	@echo "=== Running the password layouts' tests ==="
	@$(B)/test_keys_layout
	@echo ""
	@touch $@

$(OK)/test_keys_place: $(B)/test_keys_place | $(OK)
	@echo "=== Running test_keys_place ==="
	@$(B)/test_keys_place
	@echo ""
	@touch $@

$(OK)/test_firmware: $(B)/test_firmware | $(OK)
	@echo "=== Running the installer's firmware pick tests ==="
	@$(B)/test_firmware
	@echo ""
	@touch $@

$(OK)/test_home_keys: test_home_keys.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running home key provisioning tests ==="
	@sh test_home_keys.sh
	@echo ""
	@touch $@

$(OK)/test_ping_range: test_ping_range.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running ping range test (command line vs the uid floor) ==="
	@sh test_ping_range.sh
	@echo ""
	@touch $@

$(OK)/test_kcfg_loader: test_kcfg_loader.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running loader kernels test (no firmware command line) ==="
	@sh test_kcfg_loader.sh
	@echo ""
	@touch $@

$(OK)/test_kcfg_lockdown: test_kcfg_lockdown.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running dom0 kernel lockdown test (the pinned lines) ==="
	@sh test_kcfg_lockdown.sh
	@echo ""
	@touch $@

$(OK)/test_panel_menu: test_panel_menu.sh $(SRC_TREE) | $(OK)
	@echo "=== Running test_panel_menu (each panel on each menu) ==="
	@sh test_panel_menu.sh
	@echo ""
	@touch $@

$(OK)/test_fork_sites: test_fork_sites.sh $(SRC_TREE) | $(OK)
	@echo "=== Running fork-site test (each fork, its child's sweep) ==="
	@sh test_fork_sites.sh
	@echo ""
	@touch $@

$(OK)/test_kernel_patches: test_kernel_patches.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running kernel patch test (each patch, its checked line) ==="
	@sh test_kernel_patches.sh $(BUILDDIR)
	@echo ""
	@touch $@

# swm-vmm's options for a whole GPU (-C, -V, -A): the shipped VMM made
# first, its make the judge of what is stale; no KVM needed.
$(OK)/test_vmm_args: test_vmm_args.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running swm-vmm's whole-GPU options (-C, -V, -A) ==="
	@cd ../vmm && $(MAKE) -s BUILDDIR=$(BUILDDIR)
	@sh test_vmm_args.sh $(BUILDDIR)/vmm/swm-vmm
	@echo ""
	@touch $@

# check-vfio's inner kernel named by check-vfio alone, never signed; no
# kernel needed.
$(OK)/test_vfio_l2: test_vfio_l2.sh $(SRC_TREE) | $(OK)
	@echo "=== Running check-vfio's inner kernel, never shipped ==="
	@sh test_vfio_l2.sh
	@echo ""
	@touch $@

$(OK)/test_screen: $(B)/test_screen $(BUILDDIR)/bin/scrotwmd/swm-screen | $(OK)
	@echo "=== Running the screen (swm-screen) ==="
	@$(B)/test_screen $(BUILDDIR)/bin/scrotwmd/swm-screen
	@echo ""
	@touch $@

$(OK)/test_screen_draw: $(B)/test_screen_draw | $(OK)
	@echo "=== Running the screen's scene executor (pixman) ==="
	@$(B)/test_screen_draw
	@echo ""
	@touch $@

$(OK)/test_wl_scene: $(B)/test_wl_scene | $(OK)
	@echo "=== Running the desktop tree walked into SCENE ==="
	@$(B)/test_wl_scene
	@echo ""
	@touch $@

$(OK)/test_wl_screen: $(B)/test_wl_screen | $(OK)
	@echo "=== Running dom0's link to the screen VM ==="
	@$(B)/test_wl_screen
	@echo ""
	@touch $@

$(OK)/test_bus_msg: $(B)/test_bus_msg | $(OK)
	@echo "=== Running bus_msg unit tests ==="
	@$(B)/test_bus_msg
	@echo ""
	@touch $@

$(OK)/test_wl_log: $(B)/test_wl_log | $(OK)
	@echo "=== Running the wlroots log sink test ==="
	@$(B)/test_wl_log
	@echo ""
	@touch $@

$(OK)/test_bus_conn: $(B)/test_bus_conn | $(OK)
	@echo "=== Running bus_conn integration tests ==="
	@$(B)/test_bus_conn
	@echo ""
	@touch $@

$(OK)/test_session: $(B)/test_session $(BUILD_TREE) | $(OK)
	@echo "=== Running session unit tests ==="
	@FAIL_ON_SKIP= $(B)/test_session
	@echo ""
	@touch $@

$(OK)/test_driver: $(B)/test_driver $(BUILD_TREE) | $(OK)
	@echo "=== Running session driver tests ==="
	@$(B)/test_driver
	@echo ""
	@touch $@

$(OK)/test_helper_wire: $(B)/test_helper_wire $(BUILD_TREE) ../installer/swmtool.c ../installer/appliance.c | swmtool-test swmtool-nokey $(OK)
	@echo "=== Running helper wire tests ==="
	@$(B)/test_helper_wire
	@echo ""
	@touch $@

$(OK)/test_net_tap: $(B)/test_net_tap | $(OK)
	@echo "=== Running net tap tests (address plan; live tap needs root) ==="
	@$(B)/test_net_tap
	@echo ""
	@touch $@

$(OK)/test_net_nat: $(B)/test_net_nat | $(OK)
	@echo "=== Running net nat tests (live rule needs root) ==="
	@$(B)/test_net_nat
	@echo ""
	@touch $@

$(OK)/test_net_dns: $(B)/test_net_dns | $(OK)
	@echo "=== Running the clients' resolver tests (which, when, ip= dns0) ==="
	@$(B)/test_net_dns
	@echo ""
	@touch $@

$(OK)/test_net_time: $(B)/test_net_time | $(OK)
	@echo "=== Running dom0's clock tests (the monitor's rules, a stub clock) ==="
	@$(B)/test_net_time
	@echo ""
	@touch $@

$(OK)/test_swap_part: $(B)/test_swap_part | $(OK)
	@echo "=== Running the swap's tests (its header, its partition) ==="
	@$(B)/test_swap_part
	@echo ""
	@touch $@

$(OK)/test_swm_ntp: $(B)/test_swm_ntp | $(OK)
	@echo "=== Running swm-ntp tests (the net VM's ntpd: ours, stubs, pledge) ==="
	@$(B)/test_swm_ntp
	@echo ""
	@touch $@

$(OK)/test_net_switch: $(B)/test_net_switch | $(OK)
	@echo "=== Running net switch tests (socketpairs, no root) ==="
	@$(B)/test_net_switch
	@echo ""
	@touch $@

$(OK)/test_net_trunk: $(B)/test_net_trunk | $(OK)
	@echo "=== Running net trunk tests (the monitor's book, no VM) ==="
	@$(B)/test_net_trunk
	@echo ""
	@touch $@

$(OK)/test_mon_sync: $(B)/test_mon_sync | $(OK)
	@echo "=== Running sync channel tests (the records, the relay) ==="
	@$(B)/test_mon_sync
	@echo ""
	@touch $@

$(OK)/test_mon_gfx: $(B)/test_mon_gfx | $(OK)
	@echo "=== Running vmm-gfx book tests (start, end pipe, reap) ==="
	@$(B)/test_mon_gfx
	@echo ""
	@touch $@

$(OK)/test_dom0_floor: $(B)/test_dom0_floor | $(OK)
	@echo "=== Running dom0's floor tests (memory.min, scrotwm-gfx) ==="
	@$(B)/test_dom0_floor
	@echo ""
	@touch $@

$(OK)/test_mon_gfxvm: $(B)/test_mon_gfxvm | $(OK)
	@echo "=== Running the gfx VM book tests (the tree, the configs, slots, end) ==="
	@$(B)/test_mon_gfxvm
	@echo ""
	@touch $@

$(OK)/test_mon_screen: $(B)/test_mon_screen | $(OK)
	@echo "=== Running the screen VM book tests (the configs, launch, end) ==="
	@$(B)/test_mon_screen
	@echo ""
	@touch $@

$(OK)/test_mon_log: $(B)/test_mon_log | $(OK)
	@echo "=== Running test_mon_log ==="
	@$(B)/test_mon_log
	@echo ""
	@touch $@

$(OK)/test_mon_wifi: $(B)/test_mon_wifi | $(OK)
	@echo "=== Running the dom0's Wi-Fi choice tests ==="
	@$(B)/test_mon_wifi
	@echo ""
	@touch $@

$(OK)/test_gpu_top: $(B)/test_gpu_top | $(OK)
	@echo "=== Running F2's GPU tests ==="
	@$(B)/test_gpu_top
	@echo ""
	@touch $@

$(OK)/test_net_wifi: $(B)/test_net_wifi | $(OK)
	@echo "=== Running the net VM's supplicant words tests ==="
	@$(B)/test_net_wifi
	@echo ""
	@touch $@

$(OK)/test_mon_netfw: $(B)/test_mon_netfw | $(OK)
	@echo "=== Running the trunk's firmware archive tests ==="
	@$(B)/test_mon_netfw
	@echo ""
	@touch $@

$(OK)/test_mon_place_wire: $(B)/test_mon_place_wire | $(OK)
	@echo "=== Running test_mon_place_wire ==="
	@$(B)/test_mon_place_wire
	@touch $@

$(OK)/test_libtt: $(B)/test_libtt | $(OK)
	@echo "=== Running test_libtt ==="
	@$(B)/test_libtt
	@touch $@

$(OK)/test_mon_tm: $(B)/test_mon_tm | $(OK)
	@echo "=== Running test_mon_tm ==="
	@$(B)/test_mon_tm
	@touch $@

$(OK)/test_qz: $(B)/test_qz | $(OK)
	@echo "=== Running test_qz ==="
	@$(B)/test_qz
	@touch $@

$(OK)/test_f11_screen: $(B)/test_f11_screen | $(OK)
	@echo "=== Running test_f11_screen ==="
	@$(B)/test_f11_screen
	@touch $@

$(OK)/test_f2_engine: $(B)/test_f2_engine | $(OK)
	@echo "=== Running test_f2_engine ==="
	@$(B)/test_f2_engine
	@touch $@

$(OK)/test_fscreen: $(B)/test_fscreen | $(OK)
	@echo "=== Running test_fscreen ==="
	@$(B)/test_fscreen
	@touch $@

$(OK)/test_f6_io: $(B)/test_f6_io | $(OK)
	@echo "=== Running test_f6_io ==="
	@$(B)/test_f6_io
	@touch $@

$(OK)/test_f7_detail: $(B)/test_f7_detail | $(OK)
	@echo "=== Running test_f7_detail ==="
	@$(B)/test_f7_detail
	@touch $@

$(OK)/test_f9_table: $(B)/test_f9_table | $(OK)
	@echo "=== Running test_f9_table ==="
	@$(B)/test_f9_table
	@touch $@

$(OK)/test_wl_answer: $(B)/test_wl_answer | $(OK)
	@echo "=== Running test_wl_answer ==="
	@$(B)/test_wl_answer
	@touch $@

$(OK)/test_dev_agent: $(B)/test_dev_agent | $(OK)
	@echo "=== Running test_dev_agent ==="
	@$(B)/test_dev_agent
	@touch $@

$(OK)/test_nl_redirect: $(B)/test_nl_redirect | $(OK)
	@echo "=== Running test_nl_redirect (the redirect needs root) ==="
	@$(B)/test_nl_redirect
	@touch $@

$(OK)/test_uplink_bench: $(B)/test_uplink_bench $(B)/uplink_bench | $(OK)
	@echo "=== Running test_uplink_bench ==="
	@$(B)/test_uplink_bench
	@touch $@

$(OK)/test_panel_gate: $(B)/test_panel_gate | $(OK)
	@echo "=== Running test_panel_gate ==="
	@$(B)/test_panel_gate
	@echo ""
	@touch $@

$(OK)/test_mon_points: $(B)/test_mon_points | $(OK)
	@echo "=== Running test_mon_points ==="
	@$(B)/test_mon_points
	@echo ""
	@touch $@

$(OK)/test_backup_place: $(B)/test_backup_place | $(OK)
	@echo "=== Running test_backup_place ==="
	@$(B)/test_backup_place
	@echo ""
	@touch $@

$(OK)/test_backup_wire: $(B)/test_backup_wire | $(OK)
	@echo "=== Running test_backup_wire ==="
	@$(B)/test_backup_wire
	@echo ""
	@touch $@

$(OK)/test_mon_async: $(B)/test_mon_async | $(OK)
	@echo "=== Running async channel tests (the pair, the record, drops) ==="
	@$(B)/test_mon_async
	@echo ""
	@touch $@

$(OK)/test_net_dhcp: $(B)/test_net_dhcp | $(OK)
	@echo "=== Running net dhcp tests (build, parse, lease check) ==="
	@$(B)/test_net_dhcp
	@echo ""
	@touch $@

$(OK)/test_dhcp_flags: test_dhcp_flags.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running the DHCP engine's build flags (dom0, net VM, neither) ==="
	@sh test_dhcp_flags.sh "$(CC)" "$(CFLAGS)" $(BUILDDIR)/bin/scrotwmd/net_dhcp.o
	@echo ""
	@touch $@

$(OK)/test_dmcrypt: $(B)/test_dmcrypt | $(OK)
	@echo "=== Running dmcrypt dataplane test (real mapping needs root) ==="
	@$(B)/test_dmcrypt
	@echo ""
	@touch $@

$(OK)/test_dom0_paths: $(B)/test_dom0_paths $(BUILD_TREE) | $(OK)
	@echo "=== Running dom0 path rules (fstab mount points, image labels) ==="
	@$(B)/test_dom0_paths
	@echo ""
	@touch $@

$(OK)/test_monitor_keys: $(B)/test_monitor_keys | $(OK)
	@echo "=== Running monitor keys tests (held master, handoff file) ==="
	@$(B)/test_monitor_keys
	@echo ""
	@touch $@

$(OK)/test_provision: $(B)/test_provision $(BUILD_TREE) | $(OK)
	@echo "=== Running the provisioner test (its image half needs root) ==="
	@$(B)/test_provision
	@echo ""
	@touch $@

# test_appliance's legs (TA_LEGS; legs[] in test_appliance.c), an area of
# the installer each: each leg its own run and stamp, so make -j runs them
# at once and a run after a failure runs only the legs not passed since.
# Every leg passed is every check one whole run makes.  check-ta-<leg>
# runs one leg, check-ta every leg, check-ta-pr the legs a change touches;
# check-ta-root-<leg>, check-ta-root and check-ta-root-pr the same as root.
TA_LEGS_ALL = release nicrom plan layout byol answer fill update passwd cli \
	install
# test_appliance holds its legs[] to this list: a leg in one alone fails.
TA_LEG_NAMES = -DTA_LEG_NAMES='"$(TA_LEGS_ALL)"'
TA_IN = $(B)/test_appliance ../scripts/appliance/read-boot-log.sh \
	$(B)/mkkeys $(B)/conf_check $(B)/xbps_standin
TA_OKS = $(TA_LEGS_ALL:%=$(OK)/test_appliance-%)
$(OK)/test_appliance: $(TA_OKS)
	@touch $@
$(TA_OKS): $(OK)/test_appliance-%: $(TA_IN) $(BUILD_TREE) | $(OK)
	@echo "=== Running the appliance lay-down test's $* leg (its root half skips) ==="
	@TA_LEGS=$* $(B)/test_appliance
	@echo ""
	@touch $@
TA_CHECKS = $(TA_LEGS_ALL:%=check-ta-%)
check-ta: $(TA_CHECKS)
$(TA_CHECKS): check-ta-%: $(TA_IN)
	@echo "=== Running the appliance lay-down test's $* leg ==="
	@TA_LEGS=$* $(B)/test_appliance

# The legs a change runs (check-ta-pr): ta_pick.sh, from git diff against
# the merge base with TA_BASE and what each binary a leg runs was built
# from (ta_deps.sh: its kept command, its objects' dependency files and
# its link map), then those legs; a pick of none makes none.
# check-ta-root-pr picks as root, runbox's and keys_open_disk's too.
TA_BASE = origin/main
TA_MAP = -Wl,-Map=$@.map
TA_DEPS = $(addprefix $(B)/,$(addsuffix .tadeps,test_appliance mkkeys \
	swmtool-test swmtool-nokey conf_check xbps_standin swm-vmm))
TA_ROOT_DEPS = $(B)/runbox.tadeps $(B)/keys_open_disk.tadeps
$(B)/%.tadeps: $(B)/% ta_deps.sh
	sh ta_deps.sh $(BUILDDIR) $< > $@.new && mv $@.new $@
# swm-vmm when it is built: the install leg's place runs it.
$(B)/swm-vmm.tadeps: $(wildcard $(BUILDDIR)/vmm/swm-vmm) ta_deps.sh
	$(if $(filter %swm-vmm,$^),sh ta_deps.sh $(BUILDDIR) $< > $@.new && \
	    mv $@.new $@,: > $@)
check-ta-pr: $(TA_DEPS)
check-ta-root-pr: $(TA_DEPS) $(TA_ROOT_DEPS)
check-ta-pr check-ta-root-pr:
	@legs=$$(TA_LEGS_ALL='$(TA_LEGS_ALL)' sh ta_pick.sh $(B) $(TA_BASE) \
	    $(if $(findstring root,$@),root,user)) && \
	    echo "=== test_appliance legs for the change from $(TA_BASE): $${legs:-none} ===" && \
	    for l in $$legs; do echo $(subst -pr,,$@)-$$l; done | \
	    xargs -r $(MAKE)

$(OK)/test_appliance_release: $(B)/test_appliance_release $(BUILD_TREE) | $(OK)
	@echo "=== Running the appliance's slot configs, as a release build ==="
	@$(B)/test_appliance_release
	@echo ""
	@touch $@

$(OK)/test_shm_alloc: $(B)/test_shm_alloc | $(OK)
	@echo "=== Running scrotwmd allocator tests ==="
	@$(B)/test_shm_alloc
	@echo ""
	@touch $@

$(OK)/test_gkms: $(B)/test_gkms | $(OK)
	@echo "=== Running a VM's frames on its GPU device ==="
	@$(B)/test_gkms
	@echo ""
	@touch $@

$(OK)/test_isolation: $(B)/test_isolation $(BUILD_TREE) | $(OK)
	@echo "=== Running isolation guard tests ==="
	@$(B)/test_isolation
	@echo ""
	@touch $@

$(OK)/test_vcon: $(B)/test_vcon | $(OK)
	@echo "=== Running virtio console device tests ==="
	@$(B)/test_vcon
	@echo ""
	@touch $@

$(OK)/test_vblk: $(B)/test_vblk | $(OK)
	@echo "=== Running virtio block device tests ==="
	@$(B)/test_vblk
	@echo ""
	@touch $@

$(OK)/test_vgpu: $(B)/test_vgpu | $(OK)
	@echo "=== Running test_vgpu ==="
	@$(B)/test_vgpu
	@echo ""
	@touch $@

$(OK)/test_vgfx: $(B)/test_vgfx | $(OK)
	@echo "=== Running test_vgfx ==="
	@$(B)/test_vgfx
	@echo ""
	@touch $@

$(OK)/test_vgfx_i915: $(B)/test_vgfx_i915 | $(OK)
	@echo "=== Running test_vgfx_i915 ==="
	@$(B)/test_vgfx_i915
	@echo ""
	@touch $@

$(OK)/test_vgfx_vkr: $(B)/test_vgfx_vkr | $(OK)
	@echo "=== Running test_vgfx_vkr ==="
	@$(B)/test_vgfx_vkr
	@echo ""
	@touch $@

$(OK)/test_vgfx_vkr_gfxvm: $(B)/test_vgfx_vkr_gfxvm | $(OK)
	@echo "=== Running test_vgfx_vkr_gfxvm ==="
	@$(B)/test_vgfx_vkr_gfxvm
	@echo ""
	@touch $@

$(OK)/test_virtqueue: $(B)/test_virtqueue | $(OK)
	@echo "=== Running test_virtqueue ==="
	@$(B)/test_virtqueue
	@echo ""
	@touch $@

$(OK)/test_vballoon: $(B)/test_vballoon | $(OK)
	@echo "=== Running test_vballoon ==="
	@$(B)/test_vballoon
	@echo ""
	@touch $@

$(OK)/test_vnet: $(B)/test_vnet | $(OK)
	@echo "=== Running test_vnet ==="
	@FAIL_ON_SKIP= $(B)/test_vnet
	@echo ""
	@touch $@

$(OK)/test_vgfx_trunk: $(B)/test_vgfx_trunk | $(OK)
	@echo "=== Running test_vgfx_trunk ==="
	@$(B)/test_vgfx_trunk
	@echo ""
	@touch $@

$(OK)/test_gfxvm_map: $(B)/test_gfxvm_map | $(OK)
	@echo "=== Running test_gfxvm_map ==="
	@$(B)/test_gfxvm_map
	@echo ""
	@touch $@

$(OK)/test_gfxvm_agent: $(B)/test_gfxvm_agent | $(OK)
	@echo "=== Running test_gfxvm_agent ==="
	@$(B)/test_gfxvm_agent
	@echo ""
	@touch $@

$(OK)/test_vfs_fuse: $(B)/test_vfs_fuse | $(OK)
	@echo "=== Running test_vfs_fuse ==="
	@$(B)/test_vfs_fuse
	@echo ""
	@touch $@

$(OK)/test_virtio_fs: $(B)/test_virtio_fs | $(OK)
	@echo "=== Running test_virtio_fs ==="
	@$(B)/test_virtio_fs
	@echo ""
	@touch $@

$(OK)/test_acpi: $(B)/test_acpi | $(OK)
	@echo "=== Running ACPI table tests ==="
	@$(B)/test_acpi
	@echo ""
	@touch $@

$(OK)/test_pci: $(B)/test_pci | $(OK)
	@echo "=== Running test_pci ==="
	@$(B)/test_pci
	@echo ""
	@touch $@

$(OK)/test_vrng: $(B)/test_vrng | $(OK)
	@echo "=== Running test_vrng ==="
	@$(B)/test_vrng
	@echo ""
	@touch $@

$(OK)/test_vmm_serial: $(B)/test_vmm_serial | $(OK)
	@echo "=== Running test_vmm_serial ==="
	@$(B)/test_vmm_serial
	@echo ""
	@touch $@

$(OK)/test_sha256: $(B)/test_sha256 | $(OK)
	@echo "=== Running digest tests ==="
	@$(B)/test_sha256
	@echo ""
	@touch $@

$(OK)/test_seccomp: $(B)/test_seccomp | $(OK)
	@echo "=== Running seccomp builder tests ==="
	@$(B)/test_seccomp
	@echo ""
	@touch $@

$(OK)/test_vmm_brk: $(B)/test_vmm_brk | $(OK)
	@echo "=== Running the brk heap under the VMM filter ==="
	@$(B)/test_vmm_brk
	@echo ""
	@touch $@

$(OK)/test_fb_cmdline: $(B)/test_fb_cmdline | $(OK)
	@echo "=== Running guest cmdline parser tests ==="
	@$(B)/test_fb_cmdline
	@echo ""
	@touch $@

$(OK)/test_resolv: $(B)/test_resolv | $(OK)
	@echo "=== Running a switch client's resolver bind (the binds need root) ==="
	@$(B)/test_resolv
	@echo ""
	@touch $@

$(OK)/test_count: $(B)/test_count | $(OK)
	@echo "=== Running guest boot count, module list and os-release tests ==="
	@$(B)/test_count
	@echo ""
	@touch $@

$(OK)/test_modules: $(B)/test_modules | $(OK)
	@echo "=== Running test_modules ==="
	@$(B)/test_modules
	@echo ""
	@touch $@

$(OK)/test_osrelease: $(B)/test_osrelease | $(OK)
	@echo "=== Running test_osrelease ==="
	@$(B)/test_osrelease
	@echo ""
	@touch $@

$(OK)/test_guestrd: test_guestrd.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running make guestrd tests ==="
	@sh test_guestrd.sh
	@echo ""
	@touch $@

$(OK)/test_rootfs: test_rootfs.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running make rootfs tests ==="
	@sh test_rootfs.sh
	@echo ""
	@touch $@

$(OK)/cover: $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Coverage: the files held to 100% ==="
	@$(MAKE) --no-print-directory BUILDDIR=$(BUILDDIR) cover
	@echo ""
	@touch $@


check: $(TESTS) $(BUS_TESTS) $(SESSION_TESTS) $(SCROTWMD_TESTS) $(ISOLATION_TESTS) $(NS_CHECK) $(VMM_TESTS) $(X86_TESTS) $(B)/mkkeys $(B)/keys_open_disk swmtool-test $(OKS)


check-clean:
	rm -rf $(OK)

# The kernel targets' own properties (test_build.sh): a rebuild is
# byte-identical, a fragment line that does not take stops the build.  It
# runs make kernel, so it is not part of check; check-build runs it after
# the kernels are built (check-all).
check-build:
	@echo "=== Running build tool tests (make kernel) ==="
	@MUSLROOT="$(MUSLROOT)" sh test_build.sh
	@echo ""

# Integration tests require Xvfb + built swm-x11.
check-x11: $(TESTS)
	@echo "=== Running libswm unit tests ==="
	@$(B)/test_libswm
	@echo ""
	@echo "=== Running X11 integration tests ==="
	@$(DISPLAY_ANY) sh test_x11_integration.sh $(BUILDDIR)/bin/swm-x11/swm-x11
	@echo ""

# Wayland integration tests — headless, no GPU required.
check-wl: $(B)/wl_globals $(B)/buf_session $(B)/big_session $(B)/wl_test_client $(B)/wl_testapp $(B)/x11_test_client $(B)/ppm_region $(B)/test_session_ns $(B)/test_guru_band $(B)/wl_lock_client
	@echo "=== Running Wayland integration tests ==="
	@$(DISPLAY_ANY) sh test_wl_integration.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running the guru's band (headless, two outputs) ==="
	@$(DISPLAY_ANY) $(B)/test_guru_band $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region
	@echo ""
	@echo "=== Running the clipboard (headless, real clients) ==="
	@$(DISPLAY_ANY) sh test_clipboard.sh $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/wl_testapp \
	    $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@echo ""
	@echo "=== Running dom0 autorun test (the musl dom0 swm-wl) ==="
	@$(DISPLAY_ANY) sh test_dom0_autorun.sh
	@echo ""
	@echo "=== Running dom0 globals test (the musl dom0 swm-wl) ==="
	@$(DISPLAY_ANY) sh test_dom0_globals.sh $(B)/wl_globals $(B)/buf_session
	@echo ""
	@echo "=== Running the crop of a session's buffer to its window (headless) ==="
	@$(DISPLAY_ANY) sh test_bus_crop.sh $(BUILDDIR)/bin/swm-wl/swm-wl \
	    $(B)/big_session $(B)/ppm_region
	@echo ""
	@echo "=== Running dom0 dma-buf test (a scrotwmd session, no screen VM: copy mode) ==="
	@$(DISPLAY_ANY) sh test_dom0_dmabuf.sh $(BUILDDIR)/bin/swm-wl/swm-wl \
	    $(BUILDDIR)/bin/scrotwmd/scrotwmd $(B)/wl_test_client $(B)/ppm_region
	@echo ""
	@echo "=== Running dom0 lock test (the musl dom0 swm-wl) ==="
	@$(DISPLAY_ANY) sh test_dom0_lock.sh $(B)/wl_testapp
	@echo ""
	@echo "=== Running dom0 noexec test (the musl dom0 swm-wl as PID 1) ==="
	@$(HOST) sh test_dom0_noexec.sh $(B)/test_session_ns
	@echo ""

# End-to-end tests — bus pipe only, headless, no GPU required.
check-e2e: $(E2E_TESTS)
	@echo "=== Running e2e tests ==="
	@$(B)/test_e2e
	@echo ""

# Full compositor e2e — swm-wl + scrotwmd + test client through bus,
# including rendered-pixel verification via grim (skipped if absent).
check-compositor-e2e: $(BUILDDIR)/bin/swm-wl/testkeys/swm-wl $(B)/wl_lock_client $(B)/wl_vkbd $(B)/wl_vptr $(B)/menu_session $(B)/wl_test_client $(B)/ppm_region $(B)/wl_testapp $(B)/hup_probe $(B)/ignore_term $(B)/garbage_session $(B)/linger_session $(B)/lying_session $(B)/ctl_idle $(B)/x11_test_client $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/swm-x11/swm-x11 $(BUILDDIR)/bin/scrotwmd/scrotwmd $(BUILDDIR)/bin/scrotwmctl/scrotwmctl
	@$(DISPLAY_ANY) sh test_log_lines.sh $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@echo "=== Running two-monitor tests ==="
	@$(DISPLAY_ANY) sh test_multihead.sh $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/wl_testapp
	@echo ""
	@echo "=== Running two-monitor launcher tests ==="
	@$(DISPLAY_ANY) sh test_multihead_menu.sh $(BUILDDIR)/bin/swm-wl/swm-wl \
		$(B)/wl_test_client $(B)/ppm_region
	@echo ""
	@echo "=== Running free-window predicate tests ==="
	@$(DISPLAY_ANY) sh test_win_free.sh \
		$(BUILDDIR)/bin/swm-wl/swm-wl \
		$(B)/wl_testapp \
		$(BUILDDIR)/bin/swm-x11/swm-x11 \
		$(B)/x11_test_client \
		$(B)/ppm_region
	@echo ""
	@echo "=== Running color tests (both backends) ==="
	@$(DISPLAY_ANY) sh test_colors.sh \
		$(BUILDDIR)/bin/swm-wl/swm-wl \
		$(B)/wl_testapp \
		$(BUILDDIR)/bin/swm-x11/swm-x11 \
		$(B)/x11_test_client \
		$(B)/ppm_region
	@echo ""
	@echo "=== Running compositor e2e tests ==="
	@$(DISPLAY_ANY) sh test_compositor_e2e.sh \
		$(BUILDDIR)/bin/swm-wl/swm-wl \
		$(BUILDDIR)/bin/scrotwmd/scrotwmd \
		$(B)/wl_test_client
	@echo ""
	@echo "=== Running the control socket's tests ==="
	@$(DISPLAY_ANY) sh test_ctl.sh \
		$(BUILDDIR)/bin/swm-wl/testkeys/swm-wl \
		$(BUILDDIR)/bin/scrotwmd/scrotwmd \
		$(BUILDDIR)/bin/scrotwmctl/scrotwmctl \
		$(B)/lying_session $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""

# X11 e2e — swm-x11 under Xvfb with real XCB clients and rendered-
# pixel verification (transient stacking parity with the wayland
# tour).  Skips cleanly if Xvfb/xdotool/import are absent.
check-x11-e2e: $(B)/x11_test_client $(B)/ppm_region $(BUILDDIR)/bin/swm-x11/swm-x11
	@echo "=== Running swm-x11 e2e tests ==="
	@$(DISPLAY_ANY) sh test_x11_e2e.sh \
		$(BUILDDIR)/bin/swm-x11/swm-x11 \
		$(B)/x11_test_client \
		$(B)/ppm_region
	@echo ""
	@echo "=== Running swm-x11 two-region tests ==="
	@$(DISPLAY_ANY) sh test_x11_regions.sh \
		$(BUILDDIR)/bin/swm-x11/swm-x11 \
		$(B)/x11_test_client \
		$(B)/ppm_region
	@echo ""

# Container e2e — the real deployment path: privsep launch, container
# session, real apps, rendered-pixel verification.  Needs passwordless
# sudo + a rootfs; skips cleanly otherwise.
check-container: $(B)/runbox $(B)/wl_test_client $(B)/ppm_region $(B)/wl_testapp $(B)/x11_test_client $(B)/netprobe $(B)/secprobe $(B)/test_launch_app $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@echo "=== Running container e2e tests ==="
	@$(HOST) $(DISPLAY_FIXED) sh test_container_e2e.sh \
		$(BUILDDIR)/bin/swm-wl/swm-wl \
		$(BUILDDIR)/bin/scrotwmd/scrotwmd \
		$(B)/wl_test_client
	@echo ""
	@echo "=== Running guest pointer-coordinate tests ==="
	@$(BOXU) sh test_bus_pointer.sh \
		$(BUILDDIR)/bin/swm-wl/swm-wl \
		$(BUILDDIR)/bin/scrotwmd/scrotwmd \
		$(B)/wl_test_client
	@echo ""

# VM sessions — needs /dev/kvm, swm-vmm, signed blobs, swm-wl,
# mkfs.xfs and fallocate; the privsep leg and the volume tool
# additionally want passwordless sudo.  Skips honestly where any of
# that is missing.
# The rootfs the VM's volume is made from: the one check-container uses.
ROOTFS ?= $(HOME)/scrotwmos-root
# The monitor under a container that floods its standard error for 60 s:
# needs passwordless sudo, wtype and the rootfs.
check-mon-flood: $(B)/runbox $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@ROOTFS=$(ROOTFS) $(BOXU) sh test_mon_flood.sh $(BUILDDIR)/bin/swm-wl/swm-wl \
	    $(BUILDDIR)/bin/scrotwmd/scrotwmd

# The switch suite alone: the one a stage's e2e run is, on the musl
# swm-wl and swm-vmm a TEST appliance ships, this tree's, in its own
# directory in the root (the top Makefile's MUSL_TBD); the swm-wl the
# top Makefile's MUSL_WL_TEST.
MUSL_ROOTDIR = $(abspath $(if $(MUSLROOT),$(MUSLROOT),$(HOME)/musl-dev))
MUSLTREE = $(MUSL_ROOTDIR)/muslbuild/tree$(abspath $(CURDIR)/..)

# fuzz_vgfx_race through the gfx VM (test_gfxvm_fuzz.sh): the top
# Makefile's check-gfx-fuzz, after dom0's, its fuzzer and dom0's vmm-gfx
# built in the musl root.  Needs root and /dev/kvm.
check-gfxvm-fuzz: $(B)/gfxvm_fuzz $(B)/trunk_bench
	@FAIL_ON_SKIP=1 sh test_gfxvm_fuzz.sh $(MUSL_ROOTDIR) \
	    $(MUSLTREE)/bin/vmm-gfx $(MUSLTREE)/bin/vmm-gfx/vmm-gfx
# In L1 (test_vm_switch_boot.sh): the net VM takes its uplink whole from
# the box the dom0 holds as PID 1.  L1KERNEL: the top Makefile's nested
# L1 kernel, check-handoff's.
check-vm-switch: $(BUILDDIR)/bin/scrotwmd/scrotwmd $(B)/dhcp_serve \
    $(B)/dns_serve $(B)/bulk_serve $(B)/ntp_serve $(B)/test_vm_switch \
    $(NB)/vmsw_l1
	@echo "=== Running VM switch port tests ==="
	@sh test_vm_switch_boot.sh $(L1KERNEL) $(BUILDDIR) \
	    $(MUSL_WL_TEST) $(MUSLTREE)/vmm/swm-vmm \
	    $(ROOTFS)
# The same with two wired uplinks and a broken NIC (NICS=3): run6 alone,
# the uplink moved to the second NIC past its hold.
check-vm-switch-nics: $(BUILDDIR)/bin/scrotwmd/scrotwmd $(B)/dhcp_serve \
    $(B)/dns_serve $(B)/bulk_serve $(B)/ntp_serve $(B)/test_vm_switch \
    $(NB)/vmsw_l1
	@echo "=== Running VM switch tests, three NICs ==="
	@NICS=3 sh test_vm_switch_boot.sh $(L1KERNEL) $(BUILDDIR) \
	    $(MUSL_WL_TEST) $(MUSLTREE)/vmm/swm-vmm \
	    $(ROOTFS)

# ttvm booted on its signed image, and the corners that can
# lose or corrupt a copy:
# KVM, mkfs.xfs and device-mapper, as root (sudo -n: the place mounted
# and put under dm-error).  The top Makefile's check-backup-vm builds the
# VMM, swm-tt and the image.
# The NFS and Samba server of the network place's test (netplace.user-data):
# Alpine's cloud image, its digest pinned, made once with its packages on
# qemu's own network into $(B)/netplace/base.qcow2, then booted offline on
# the test's private bridge, an overlay each run.  The one step that needs
# the internet; its marker, "netplace: made", on the serial.
NETPLACE_IMG = generic_alpine-3.24.1-x86_64-bios-cloudinit-r0.qcow2
NETPLACE_URL = https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/cloud/$(NETPLACE_IMG)
NETPLACE_SHA512 = 8d756f6fc7653daa4fb4e2e213d8a66007bcb1e5a846e28891af62c47b90685c694486c2746099ad99e9e8f5278db76b69d11dfe1e9361aa4c8406df16929a9c
NP = $(B)/netplace
$(NP)/alpine.qcow2:
	mkdir -p $(@D)
	curl -fsSL --max-time 900 -o $@.part $(NETPLACE_URL)
	echo "$(NETPLACE_SHA512)  $@.part" | sha512sum -c --quiet -
	mv $@.part $@
$(NP)/base.qcow2: $(NP)/alpine.qcow2 netplace.user-data
	rm -rf $(NP)/seed $@.part
	mkdir -p $(NP)/seed
	cp netplace.user-data $(NP)/seed/user-data
	printf 'instance-id: netplace\nlocal-hostname: netplace\n' > \
	    $(NP)/seed/meta-data
	mkisofs -quiet -o $(NP)/seed.iso -V cidata -J -r $(NP)/seed
	cp $(NP)/alpine.qcow2 $@.part
	qemu-img resize -q $@.part 2G
	timeout 900 qemu-system-x86_64 -machine accel=kvm -cpu host -m 1024 \
	    -nographic -no-reboot -serial file:$(NP)/made.log -monitor none \
	    -drive file=$@.part,if=virtio,format=qcow2 \
	    -drive file=$(NP)/seed.iso,if=virtio,format=raw,readonly=on \
	    -netdev user,id=n0 -device virtio-net-pci,netdev=n0
	grep -q 'netplace: made' $(NP)/made.log || \
	    { tail -40 $(NP)/made.log >&2; rm -f $@.part; exit 1; }
	mv $@.part $@
netplace-vm: $(NP)/base.qcow2

# TM_DAYS (92), TM_STEP_S (0) and TM_SEED (1) through the environment.
check-months: $(B)/runbox $(B)/test_months swmtool-test
	@echo "=== Running test_months ==="
	@unset LD_PRELOAD; $(BOX) env FAIL_ON_SKIP=1 TM_DAYS=$${TM_DAYS:-92} \
	    TM_STEP_S=$${TM_STEP_S:-0} TM_SEED=$${TM_SEED:-1} $(B)/test_months \
	    $(abspath ..)

check-backup-vm: $(B)/runbox $(B)/test_backup_vm $(B)/test_place_tool $(B)/test_mon_place \
    $(NP)/base.qcow2 swmtool-test swmtool-nokey check-ttd-nfs
	@echo "=== Running test_backup_vm ==="
	@unset LD_PRELOAD; $(BOX) env FAIL_ON_SKIP=1 $(B)/test_backup_vm \
	    $(abspath ..)
	@echo "=== Running test_place_tool ==="
	@unset LD_PRELOAD; $(BOX) env FAIL_ON_SKIP=1 $(B)/test_place_tool \
	    $(abspath ..)
	@echo "=== Running test_mon_place ==="
	@unset LD_PRELOAD; $(BOX) env FAIL_ON_SKIP=1 $(B)/test_mon_place \
	    $(abspath ..)

# test_ttd's outer bound, in seconds: a hung step ends the run (its trap
# cleans up), the box's end kills what is left.  One run at a time, any
# checkout's or user's (TTD_LOCK, root's, in the host's /run: not a
# sticky directory): each holds /swmdata, /ttdplace, the root's mapping
# (swmstore-root), /points and brd's /dev/ram0.
TTD_TIMEOUT = 1800
TTD_LOCK = sudo -n --preserve-env flock /run/scrotwmos-ttd.lock
# byol's place on the NFS export of the network place's server, in a
# network namespace of its own (netplace_run), mounted in the test's own
# mount namespace.
check-ttd-nfs: $(B)/runbox $(B)/netplace_run $(NP)/base.qcow2 test_ttd.sh \
    ttd_place.sh tally.sh $(BUILDDIR)/installer/swmtool \
    $(BUILDDIR)/bin/ttd/ttd $(BUILDDIR)/bin/tt/tt \
    $(BUILDDIR)/bin/swm-exchange/swm-exchange $(B)/point_hold | $(B)/ttdnfs
	@echo "=== Running byol's place on NFS (test_ttd.sh nfs) ==="
	@unset LD_PRELOAD; $(TTD_LOCK) $(BOX) timeout -k 30 $(TTD_TIMEOUT) \
	    env FAIL_ON_SKIP=1 $(B)/netplace_run $(B)/ttdnfs $(abspath ..) \
	    sh test_ttd.sh $(BUILDDIR) nfs
$(B)/ttdnfs:
	mkdir -p $@
.PHONY: check-ttd-nfs

check-vm: $(B)/runbox $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/swm-wl/testkeys/swm-wl $(B)/ppm_region $(B)/dhcp_serve \
    $(B)/dns_serve $(BUILDDIR)/bin/scrotwmd/scrotwmd \
    $(B)/bulk_serve $(B)/ntp_serve $(B)/vm_wire_test \
    $(B)/test_template_end $(B)/vgpu_client $(B)/vgfx_fake \
    $(B)/vm_color_client $(B)/win_copy $(B)/pci_client $(B)/panic_client \
    vmm-pcitest $(B)/trunk_echo $(B)/trunk_bench \
    $(B)/vgfx_fake_static $(B)/jail_probe $(B)/gfxvm_kill \
    $(B)/wl_testapp $(B)/x11_test_client \
    $(BUILDDIR)/bin/scrotwmctl/scrotwmctl
	@echo "=== Running make volume tests ==="
	@$(BOXU) sh test_volume.sh
	@echo ""
	@echo "=== Running VM session tests ==="
	@ROOTFS=$(ROOTFS) $(BOXU) sh test_vm_session.sh \
	    $(BUILDDIR)/bin/swm-wl/testkeys/swm-wl
	@echo ""
	@echo "=== Running VM share tests ==="
	@ROOTFS=$(ROOTFS) $(BOXU) sh test_vm_share.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running VM balloon tests ==="
	@ROOTFS=$(ROOTFS) $(BOXU) sh test_vm_balloon.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running VM sandbox (browser) tests ==="
	@ROOTFS=$(ROOTFS) $(HOST) sh test_vm_sandbox.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running VM limits tests ==="
	@ROOTFS=$(ROOTFS) $(BOXU) sh test_vm_limits.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running VM GPU tests ==="
	@$(BOXU) sh test_vm_gpu.sh $(MUSLTREE)/bin/vmm-gfx/vmm-gfx
	@echo ""
	@echo "=== Running VM PCI bus tests ==="
	@$(BOXU) sh test_vm_pci.sh $(PCITEST)/vmm/swm-vmm $(PCICENSUS)/vmm/swm-vmm
	@echo ""
	@echo "=== Running VM panic tests ==="
	@$(BOXU) sh test_vm_panic.sh
	@echo ""
	@echo "=== Running the gfx VM's trunk tests ==="
	@$(BOXU) sh test_vm_trunk.sh
	@echo ""
	@echo "=== Running the gfx VM's image tests ==="
	@ROOTFS=$(ROOTFS) $(BOXU) sh test_vm_gfxvm.sh $(MUSLTREE)/bin/vmm-gfx/vmm-gfx \
	    $(BUILDDIR)/agent/scrotwmd-swap
	@echo ""
	@echo "=== Running VM browser tab tests ==="
	@ROOTFS=$(ROOTFS) $(BOXU) sh test_vm_browser_tabs.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running a template's own end ==="
	@$(BOX) env FAIL_ON_SKIP=1 ROOTFS=$(ROOTFS) $(B)/test_template_end \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/vmm/swm-vmm
	@echo ""

# A disposable's cold start, key press to first frame, held to a bar
# (test_vm_cold.sh): a timing, so its own suite, run alone.
check-vm-cold: $(B)/runbox $(B)/wl_testapp
	@echo "=== Running a disposable's cold start ==="
	@ROOTFS=$(ROOTFS) $(BOXU) sh test_vm_cold.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""

# A VM's frames as dma-bufs, on the
# measure's test build.  The monitor gives a VM a GPU only once it has
# read the box's GPUs, which it does only as PID 1 on a kernel with
# pci-stub (lib/libsession/gpu.h, GPU_BOX_READ): from a checkout the VM
# gets -G none.  So not in check-vm, where it could only skip, and run
# here with FAIL_ON_SKIP=1: a run that cannot reach the path fails.
check-vm-dmabuf: $(B)/runbox $(B)/ppm_region
	@echo "=== Running a VM's frames as dma-bufs ==="
	@# vmm-gfx where the monitor finds it in a checkout (privsep.c,
	@# monitor_gfx_find): the musl one, when built.
	@[ ! -x $(MUSLTREE)/bin/vmm-gfx/vmm-gfx ] || install -D -m 0755 \
	    $(MUSLTREE)/bin/vmm-gfx/vmm-gfx $(BUILDDIR)/vmm-gfx/vmm-gfx
	@FAIL_ON_SKIP=1 ROOTFS=$(ROOTFS) $(BOXU) sh test_vm_dmabuf.sh \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region
	@echo ""

# swmtool install, end to end against a loop-mounted image.  Needs root,
# the Void install tools and a reachable xbps repo; it skips cleanly when
# any is absent, so it is safe to leave in the ladder on a plain box.
check-install: $(BUILDDIR)/installer/swmtool $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo "=== Running swmtool install integration test ==="
	@$(HOST) sh test_install.sh

# The serial console driver: a small C expect-alike that watches the
# guest serial and types a reply when a prompt appears.  Shared by the
# encrypted-boot test (username/password at byol's stub) and the swmstub
# test (username/password at the appliance's stub).  C, so the regress tree needs no
# interpreter.
$(B)/qemu_console: private cmd_cc = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ qemu_console.c ../lib/libcompat/rw.c ../lib/libkeys/keys_layout.c
$(B)/qemu_console: qemu_console.c ../lib/libcompat/rw.c ../lib/libkeys/keys_layout.c \
    ../lib/libkeys/keys_layout.h ../lib/libkeys/keys_layout_tab.h $(MKDEPS) | $(B)
	$(cmd_cc)

# Boots the installed image under qemu/OVMF and reads the serial console.
# Needs root, kvm, edk2 and a repo; skips cleanly otherwise.
check-boot: $(BUILDDIR)/installer/swmtool $(BUILDDIR)/bin/scrotwmd/scrotwmd \
    $(B)/qemu_console $(B)/tpm_unseal
	@echo "=== Running swmtool install boot test (qemu/OVMF) ==="
	@$(HOST) sh test_boot.sh

# mkkeys lays a test ESP through the installer's provisioner (provision.c)
# and reads back what a harness needs the way the stub does: the stub
# unwraps what the installer writes, and the round trip is the test.
$(B)/mkkeys: private cmd_cc = $(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) $(TA_MAP) -o $@ mkkeys.c ../installer/provision.c ../installer/execute.c -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)
$(B)/mkkeys: mkkeys.c ../installer/provision.c ../installer/execute.c $(LIBSESSION) ../installer/install.h ../installer/provision.h ../lib/libkeys/keys.h ../lib/libsession/session.h $(LIBKEYS) $(LIBCOMPAT) $(MKDEPS) | $(B)
	$(cmd_cc)
	@$(call keep_cmd,$(cmd_cc))

# The host tools the appliance proof drives (make check-appliance): the
# serial console driver, the RAM scan, the stub-way key reader, and the
# time travel suite.
appliance-tools: $(B)/qemu_console $(B)/qmp $(B)/handoff_scan \
    $(B)/keys_open_disk $(B)/ppm_region $(B)/test_travel swmtool-test

# Time travel on the installed box, through its points and a USB backup
# place: ten boots of a copy
# of the disk the install proof laid down, run by mk/proof.mk
# (make check-appliance) as root.
$(B)/test_travel: netplace.c $(RO)/e2e.o $(LIBCOMPAT) netplace.h \
    ../lib/libsession/session.h
$(B)/test_travel: private CFLAGS += -DREGRESS_DIR=\"$(CURDIR)\"
$(B)/test_travel: | $(B)/qemu_console $(B)/keys_open_disk $(B)/dhcp_serve $(B)/swmtool-proof

# F10's sleep and the switch's resume under QEMU (S3, then a QMP wake),
# on a disk the install proof kept.  KVM box only: /dev/kvm with nested
# KVM.  Make the disk with `make install-proof PHASE2=0`, copy
# build/install-proof/w/target.img (the test writes it; the proof's
# stages keep theirs), then `make check-sleep-resume IMG=<the copy>`.
# Not in check-all: it needs that disk.
$(B)/test_sleep_resume: $(RO)/e2e.o $(LIBSESSION) $(LIBCOMPAT)

check-sleep-resume: $(B)/qemu_console $(B)/test_sleep_resume
	@echo "=== Running sleep and resume (S3 under QEMU) ==="
	@env FAIL_ON_SKIP=1 IMG=$(IMG) $(B)/test_sleep_resume $(B)/qemu_console

# A VM session's own end at the power button, under QEMU: the decoy
# world's VM powers itself off.  The same kept disk and box as
# check-sleep-resume: `make check-power-off IMG=<path>`.  Not in
# check-all: it needs that disk.
$(B)/test_power_off: $(RO)/e2e.o $(LIBSESSION) $(LIBCOMPAT)

check-power-off: $(B)/qemu_console $(B)/test_power_off
	@echo "=== Running a VM session's power-off (under QEMU) ==="
	@env FAIL_ON_SKIP=1 IMG=$(IMG) $(B)/test_power_off $(B)/qemu_console

# A template's own end, as root on this host: one VM with no network, its
# image's mark read while it runs and after the compositor ends.  Nothing
# on the host is changed.  In check-vm too.
check-template-end: $(B)/runbox $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/test_template_end
	@echo "=== Running a template's own end ==="
	@$(BOX) env FAIL_ON_SKIP=1 ROOTFS=$(ROOTFS) $(B)/test_template_end \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/vmm/swm-vmm

# The keys tests alone, for a libkeys change: minutes, not make test's hours.
check-keys: $(B)/test_keys
	@echo "=== Running keys.wrap boot-crypto tests ==="
	@$(B)/test_keys

# The session launcher's tests alone, the dom0 fstab's, and the
# monitor's keys and share, as root.
check-session: $(B)/runbox $(B)/test_session $(B)/test_dom0_paths $(B)/test_monitor_keys $(B)/test_dmcrypt
	@echo "=== Running session unit tests as root ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_session
	@echo "=== Running dom0 path rules as root (LABEL= lines on loop devices) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_dom0_paths
	@echo "=== Running monitor_keys tests as root (the share mounted) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_monitor_keys
	@echo "=== Running dm-crypt tests as root (open's reaped) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_dmcrypt

# The installer's tests alone: the answer file, the wizard, the lay-down.
check-installer: $(B)/test_answer $(B)/test_appliance $(B)/test_appliance_release $(B)/test_provision $(B)/test_media_done
	@echo "=== Running answer-file parser tests ==="
	@$(B)/test_answer
	@echo "=== Running install wizard test (scripted answers, fixture disk) ==="
	@sh test_plan_gen.sh
	@echo "=== Running the appliance lay-down test ==="
	@$(B)/test_appliance
	@echo "=== Running the appliance's slot configs, as a release build ==="
	@$(B)/test_appliance_release
	@echo "=== Running the provisioner test (its image half needs root) ==="
	@$(B)/test_provision
	@echo "=== Running media-init Done test (reboot, shell, shutdown) ==="
	@$(B)/test_media_done
	@echo "=== Running media-init Wi-Fi join test (scan, join, timed) ==="
	@sh test_media_wifi.sh
	@echo "=== Running media-init questions test (menus, erase, layout) ==="
	@sh test_media_ask.sh

# Boots the EFI stub under qemu/OVMF and drives its console.
# Needs only qemu + edk2 (no disk, no root, no kvm); skips otherwise.
# TEST_STUB: the top Makefile's, the stubs on the TEST key.
check-stub: $(TEST_STUB)/swmstub.efi $(TEST_STUB)/swminstall.efi \
    $(B)/qemu_console $(B)/mkkeys
	@echo "=== Running swmstub boot test (qemu/OVMF) ==="
	@sh test_stub.sh $(TEST_STUB)

# Boots the real `host` EFISTUB kernel through the stub under qemu/OVMF.
# Skips cleanly when the host kernel is not built (check-kernel builds
# guest-std; this needs `make kernel-host`).
check-hostboot: $(TEST_STUB)/swmstub.efi $(B)/qemu_console $(B)/mkkeys \
    $(B)/handoff_scan $(B)/ppm_region
	@echo "=== Running host EFISTUB kernel boot test (qemu/OVMF) ==="
	@sh test_host_boot.sh $(TEST_STUB)

# Namespace security tests — require CAP_SYS_ADMIN.
# Usage: make check-ns ROOTFS=/path/to/rootfs
# The brk heap on musl: test_vmm_brk static in the musl root (MUSLROOT,
# default ~/musl-dev), run under the VMM filter.  The chroot needs root.
check-musl-vmm:
	@sudo -n env FAIL_ON_SKIP=1 $(if $(MUSLROOT),MUSLROOT=$(MUSLROOT)) \
	    sh test_vmm_brk_musl.sh

# ns_verifier must be installed in ROOTFS/bin/ns_verifier first.
# The session unit tests hold cases that only execute with
# CAP_SYS_ADMIN — cgroup limits, pdeathsig cascade, the VM pdeathsig
# shape, envp delivery, seccomp launch.  `make check` runs the same
# binary unprivileged and skips them, which is honest but proves
# nothing about them.  Here they must run, and FAIL_ON_SKIP says so.
# swmtool built with the TEST release key, for test_appliance's root half:
# the installer's own build, its binary named apart, so it is never the one
# a release ships.
swmtool-test: $(LIBKEYS)
	cd ../installer && $(MAKE) BUILDDIR=$(abspath $(BUILDDIR)) RELEASE_KEY=test KERNEL_PUB=$(TEST_KERNEL_PUB) PROG_FILE=$(abspath $(B))/swmtool-test

# swmtool built with no release key, which must lay no appliance down: its
# own name, so the test never depends on how the tree's swmtool was built.
# After swmtool-test: the two share the installer's objects.
swmtool-nokey: $(LIBKEYS) swmtool-test
	cd ../installer && $(MAKE) BUILDDIR=$(abspath $(BUILDDIR)) RELEASE_KEY= PROG_FILE=$(abspath $(B))/swmtool-nokey

# swmtool as the media's rescue has it: the TEST release key (its test
# hooks, --tree and --vmlog) and the kernel key the release's VM kernels
# are signed with, RELEASE_KEY's (the TEST kernel key when none is given),
# so it lays them beside it (test_travel's dr leg).  After swmtool-nokey:
# the three share the installer's objects.
swmtool-proof: $(LIBKEYS) swmtool-nokey
	cd ../installer && $(MAKE) BUILDDIR=$(abspath $(BUILDDIR)) RELEASE_KEY=test KERNEL_PUB=$(or $(KERNEL_PUB),$(TEST_KERNEL_PUB)) PROG_FILE=$(abspath $(B))/swmtool-proof

# The root suites (check-root), each in its box (runbox) and each a
# stamp in ROOT_OK, as make check's are in OK: make -j runs them at once,
# each one's output whole (-O, mk/jobs.mk), and a run after a failure
# runs only the suites whose inputs changed since they passed: each
# stamp's prerequisites are what its suite runs and reads.
ROOT_OK = $(OK)/root
ROOT_SUITES = test_e2elib test_dom0_floor test_mon_gfxvm test_gfxvm_jail test_vnet test_disk test_session test_net_tap test_nl_redirect test_points_root test_libtt_root test_mon_points test_backup_place test_net_nat test_net_router test_resolv test_net_isolation test_byol_ctr_net test_net_dhcp_wire test_dhcp_link test_media_dhcp test_byol_dhcp test_byol_lan0 test_byol_totp test_dom0_totp test_byol_hook test_ttd test_ttd_btrfs test_byol_recover test_byol_vmnat test_vm_boot test_ct_boot test_ct_rootless test_vm_image test_vm_addr_ns test_swm_ntp_live test_dmcrypt test_luks_interop test_dom0_paths test_provision test_appliance test_monitor_keys test_async_alerts test_guru_band dom0_panels dom0_panels_root test_dom0_noexec test_dom0_pid1
ROOT_OKS = $(addprefix $(ROOT_OK)/,$(ROOT_SUITES))
$(ROOT_OK):
	mkdir -p $@
# The built tree's signed kernels as the launcher reads them (kernel_blob.c):
# the index, its signature and the pin, and swm-vmm.  A suite that resolves
# or boots them runs again when a make signs them again, under a new key.
KERNEL_TREE = $(wildcard $(BUILDDIR)/kernel/index $(BUILDDIR)/kernel/index.sig \
    ../kernel/keys/kernel.pub $(BUILDDIR)/vmm/swm-vmm)
check-root: $(ROOT_OKS)
# The installer's sub-make makes these; it touches neither when it is
# up to date, so a stamp on them reruns only on a new binary.
$(B)/swmtool-test: swmtool-test ;
$(B)/swmtool-nokey: swmtool-nokey ;
$(B)/swmtool-proof: swmtool-proof ;

$(ROOT_OK)/test_e2elib: $(B)/runbox $(B)/test_e2elib | $(ROOT_OK)
	@echo "=== Running the e2e library as root (the drop, dumpable, netns) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_e2elib
	@echo ""
	@touch $@

$(ROOT_OK)/test_dom0_floor: $(B)/runbox $(B)/test_dom0_floor | $(ROOT_OK)
	@echo "=== Running dom0's floor as root (a vmm-gfx filled past it) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_dom0_floor -r $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_mon_gfxvm: $(B)/runbox $(B)/test_mon_gfxvm | $(ROOT_OK)
	@echo "=== Running the gfx VM's book as root (its ports' send buffer) ==="
	@$(BOX) $(B)/test_mon_gfxvm
	@echo ""
	@touch $@

$(ROOT_OK)/test_gfxvm_jail: $(B)/runbox $(B)/test_gfxvm_jail $(B)/jail_probe \
    | $(ROOT_OK)
	@echo "=== Running the gfx VM's jail of a vmm-gfx as root ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_gfxvm_jail $(B)/jail_probe
	@echo ""
	@touch $@

$(ROOT_OK)/test_vnet: $(B)/runbox $(B)/test_vnet | $(ROOT_OK)
	@echo "=== Running the net device on a real tap, which must run ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_vnet
	@echo ""
	@touch $@

$(ROOT_OK)/test_disk: $(B)/runbox $(B)/test_disk | $(ROOT_OK)
	@echo "=== Running disk selection tests as root (the kernel claim) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_disk
	@echo ""
	@touch $@

$(ROOT_OK)/test_session: $(B)/runbox $(B)/test_session $(B)/ignore_term \
    $(B)/vmjail_probe $(B)/gfxjail_probe $(KERNEL_TREE) | $(ROOT_OK)
	@echo "=== Running session unit tests as root ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_session
	@echo ""
	@touch $@

$(ROOT_OK)/test_net_tap: $(B)/runbox $(B)/test_net_tap | $(ROOT_OK)
	@echo "=== Running net tap tests as root (the live tap) ==="
	@$(BOX) $(B)/test_net_tap
	@echo ""
	@touch $@

$(ROOT_OK)/test_nl_redirect: $(B)/runbox $(B)/test_nl_redirect | $(ROOT_OK)
	@echo "=== Running test_nl_redirect as root (frames through the redirect) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_nl_redirect
	@echo ""
	@touch $@

$(ROOT_OK)/test_points_root: $(B)/runbox $(B)/test_points_root | $(ROOT_OK)
	@echo "=== Running a home's point as root (a loop XFS with reflink) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_points_root
	@echo ""
	@touch $@

$(ROOT_OK)/test_libtt_root: $(B)/runbox $(B)/test_libtt_root | $(ROOT_OK)
	@echo "=== Running libtt's homes as root (a loop XFS, each session's namespace) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_libtt_root
	@echo ""
	@touch $@

$(ROOT_OK)/test_mon_points: $(B)/runbox $(B)/test_mon_points | $(ROOT_OK)
	@echo "=== Running a home's local points, every clone (the build tree's reflink) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_mon_points
	@echo ""
	@touch $@

$(ROOT_OK)/test_backup_place: $(B)/runbox $(B)/test_backup_place | $(ROOT_OK)
	@echo "=== Running a place's work, every clone (the build tree's reflink) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_backup_place
	@echo ""
	@touch $@

$(ROOT_OK)/test_net_nat: $(B)/runbox $(B)/test_net_nat | $(ROOT_OK)
	@echo "=== Running net nat tests as root (the live rule) ==="
	@$(BOX) $(B)/test_net_nat
	@echo ""
	@touch $@

$(ROOT_OK)/test_net_router: $(B)/runbox $(B)/test_net_router | $(ROOT_OK)
	@echo "=== Running net router rules as root (a client's source, rate and cap; the lease's rules) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_net_router
	@echo ""
	@touch $@

$(ROOT_OK)/test_resolv: $(B)/runbox $(B)/test_resolv | $(ROOT_OK)
	@echo "=== Running a switch client's resolver bind as root (the binds) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_resolv
	@echo ""
	@touch $@

$(ROOT_OK)/test_net_isolation: $(B)/runbox $(B)/test_net_isolation \
    | $(ROOT_OK)
	@echo "=== Running net isolation dataplane test as root ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_net_isolation
	@echo ""
	@touch $@

$(ROOT_OK)/test_byol_ctr_net: $(B)/runbox $(B)/test_byol_ctr_net | $(ROOT_OK)
	@echo "=== Running a byol container's veth, NAT and reach as root ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_byol_ctr_net
	@echo ""
	@touch $@

$(ROOT_OK)/test_net_dhcp_wire: $(B)/runbox $(NET_DHCP) | $(ROOT_OK)
	@echo "=== Running net dhcp wire test as root (veth, scripted server) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_net_dhcp_wire $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_dhcp_link: $(B)/runbox $(B)/test_dhcp_link $(B)/dhcp_serve \
    | $(ROOT_OK)
	@echo "=== Running the DHCP engine told its link came up ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_dhcp_link $(B)/dhcp_serve
	@echo ""
	@touch $@

$(ROOT_OK)/test_media_dhcp: $(B)/runbox test_media_dhcp.sh tally.sh \
    ../scripts/appliance/media-init $(B)/dhcp_serve | $(ROOT_OK)
	@echo "=== Running the stick's DHCP try, timed (media-init, dhcpcd) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_media_dhcp.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_swm_ntp_live: $(B)/runbox test_swm_ntp_live.sh tally.sh \
    $(BUILDDIR)/bin/swm-ntp/swm-ntp $(B)/ntp_launch $(B)/ntp_serve \
    | $(ROOT_OK)
	@echo "=== Running swm-ntp live as root (its sandbox, namespaces) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_swm_ntp_live.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_byol_dhcp: $(B)/runbox test_byol_dhcp.sh tally.sh byol_root.sh \
    $(B)/dhcp_serve $(BUILDDIR)/installer/swmtool | $(ROOT_OK)
	@echo "=== Running byol's dhcpcd service, timed (its conf, dhcpcd) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_byol_dhcp.sh $(B)
	@echo ""
	@touch $@

# byol's TOTP codes (swmtool totp) with this box's TPM; a
# skip (no TPM) fails, as every root suite's does: no stamp for a run
# that proved nothing.
$(ROOT_OK)/test_byol_totp: $(B)/runbox test_byol_totp.sh tally.sh \
    $(B)/totp_code $(B)/mkkeys $(BUILDDIR)/installer/swmtool \
    $(TEST_STUB)/byolstub.efi \
    | $(ROOT_OK)
	@echo "=== Running byol's TOTP codes (swmtool totp, this box's TPM) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_byol_totp.sh $(BUILDDIR) \
	    $(TEST_STUB)/byolstub.efi
	@echo ""
	@touch $@

# dom0's TOTP codes (swmtool totp, update-boot's seal) on a loop ESP
# mkkeys lays, with this box's TPM; a skip fails, as test_byol_totp's.
$(ROOT_OK)/test_dom0_totp: $(B)/runbox test_dom0_totp.sh tally.sh \
    $(B)/totp_code $(B)/mkkeys $(B)/swmtool-test $(TEST_STUB)/swmstub.efi \
    | $(ROOT_OK)
	@echo "=== Running dom0's TOTP codes (swmtool totp, this box's TPM) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_dom0_totp.sh $(B) \
	    $(TEST_STUB)/swmstub.efi
	@echo ""
	@touch $@

# ttd, byol's time travel, on a store swmtool store make makes, its root
# mapped as a byol's; ttd and the bare
# tt beside it are made by the top make (check-root.needs).
$(ROOT_OK)/test_ttd: $(B)/runbox test_ttd.sh ttd_place.sh tally.sh \
    $(BUILDDIR)/installer/swmtool $(BUILDDIR)/bin/ttd/ttd \
    $(BUILDDIR)/bin/tt/tt $(BUILDDIR)/bin/swm-exchange/swm-exchange \
    $(B)/point_hold | $(ROOT_OK)
	@echo "=== Running ttd, byol's time travel, on a store (root) ==="
	@$(TTD_LOCK) $(BOX) timeout -k 30 $(TTD_TIMEOUT) env FAIL_ON_SKIP=1 \
	    sh test_ttd.sh $(BUILDDIR)
	@echo ""
	@touch $@
# Its place legs on a btrfs of its own (test_ttd.sh btrfs).
$(ROOT_OK)/test_ttd_btrfs: $(B)/runbox test_ttd.sh ttd_place.sh tally.sh \
    $(BUILDDIR)/installer/swmtool $(BUILDDIR)/bin/ttd/ttd \
    $(BUILDDIR)/bin/tt/tt $(BUILDDIR)/bin/swm-exchange/swm-exchange \
    $(B)/point_hold | $(ROOT_OK)
	@echo "=== Running ttd's place on a btrfs (root) ==="
	@$(TTD_LOCK) $(BOX) timeout -k 30 $(TTD_TIMEOUT) env FAIL_ON_SKIP=1 \
	    sh test_ttd.sh $(BUILDDIR) btrfs
	@echo ""
	@touch $@

# byol's kernel hook, as swmtool update writes it (byol_hook), on a
# /boot and an ESP of its own; its seal legs with this box's TPM.
$(ROOT_OK)/test_byol_hook: $(B)/runbox test_byol_hook.sh tally.sh \
    $(B)/byol_hook $(BUILDDIR)/installer/swmtool $(TEST_STUB)/byolstub.efi \
    | $(ROOT_OK)
	@echo "=== Running byol's kernel hook (ESP from the root, the seal) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_byol_hook.sh $(BUILDDIR) \
	    $(TEST_STUB)/byolstub.efi
	@echo ""
	@touch $@

# swmtool recover, byol's D booted again by the recovery phrase, as the
# stick runs it, with this box's TPM; a skip fails, as test_byol_totp's.
$(ROOT_OK)/test_byol_recover: $(B)/runbox test_byol_recover.sh tally.sh \
    $(B)/totp_code $(B)/byol_hook $(BUILDDIR)/installer/swmtool \
    $(TEST_STUB)/byolstub.efi ../Makefile ../scripts/appliance/media-init \
    | $(ROOT_OK)
	@echo "=== Running byol's recover (D by the phrase, this box's TPM) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_byol_recover.sh $(BUILDDIR) \
	    $(TEST_STUB)/byolstub.efi
	@echo ""
	@touch $@

$(ROOT_OK)/test_byol_lan0: $(B)/runbox test_byol_lan0.sh tally.sh byol_root.sh \
    $(B)/dhcp_serve $(B)/tap_hold $(BUILDDIR)/installer/swmtool | $(ROOT_OK)
	@echo "=== Running byol's bridge lan0 (fill byol-lan0, its dhcpcd conf) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_byol_lan0.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_byol_vmnat: $(B)/runbox test_byol_vmnat.sh tally.sh wait.sh \
    $(B)/nat_ensure $(B)/dns_serve $(B)/netprobe $(B)/bulk_serve \
    $(B)/frame_send \
    $(BUILDDIR)/installer/swmtool | $(ROOT_OK)
	@echo "=== Running byol's bridges vmfull0, vmguest0, vmisolated0 (swmtool vmnat, their rules) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_byol_vmnat.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_vm_addr_ns: $(B)/runbox test_vm_addr_ns.sh tally.sh $(B)/dhcp_serve \
    $(BUILDDIR)/installer/swmtool | $(ROOT_OK)
	@echo "=== Running swmtool vm list's MAC and address (lan0, dhcpcd, a gratuitous ARP) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_vm_addr_ns.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_ct_boot: $(B)/runbox test_ct_boot.sh ct_root.sh tally.sh \
    $(B)/bulk_serve $(B)/netprobe $(B)/dhcp_serve $(B)/test_ct \
    $(BUILDDIR)/installer/swmtool | \
    $(ROOT_OK)
	@echo "=== Running swmtool ct end to end (a Void root, its runsvdir, runit) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_ct_boot.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_ct_rootless: $(B)/runbox test_ct_rootless.sh ct_root.sh tally.sh \
    byol_root.sh $(B)/place_poke $(B)/dhcp_serve $(B)/test_ct \
    $(BUILDDIR)/installer/swmtool | $(ROOT_OK)
	@echo "=== Running rootless swmtool ct (allow, the place helper, a user's runs, vmnat's NICs, deny) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_ct_rootless.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_vm_boot: $(B)/runbox test_vm_boot.sh tally.sh byol_root.sh \
    $(B)/vm_guest_init $(B)/dhcp_serve $(B)/vm_con_drain \
    $(B)/tap_hold $(BUILDDIR)/installer/swmtool | $(ROOT_OK)
	@echo "=== Running swmtool vm end to end (a guest from its YAML, qemu, runit) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_vm_boot.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_vm_image: $(B)/runbox test_vm_image.sh tally.sh $(B)/vm_seed \
    $(BUILDDIR)/installer/swmtool ../vm/recipes/sizes/small.yaml \
    ../vm/recipes/sizes/medium.yaml ../vm/recipes/sizes/large.yaml | $(ROOT_OK)
	@echo "=== Running swmtool vm's images: create, clone, rm, the seed ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_vm_image.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_dmcrypt: $(B)/runbox $(B)/test_dmcrypt | $(ROOT_OK)
	@echo "=== Running dmcrypt dataplane test as root (real mapping) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_dmcrypt
	@echo ""
	@touch $@

$(ROOT_OK)/test_luks_interop: $(B)/runbox test_luks_interop.sh tally.sh \
    $(B)/dmcrypt_luks_probe $(B)/keys_data_key_file | $(ROOT_OK)
	@echo "=== Running LUKS2 interop as root (cryptsetup's image, the dom0's open) ==="
	@$(BOX) env FAIL_ON_SKIP=1 sh test_luks_interop.sh $(B)
	@echo ""
	@touch $@

$(ROOT_OK)/test_dom0_paths: $(B)/runbox $(B)/test_dom0_paths | $(ROOT_OK)
	@echo "=== Running dom0 path rules as root (LABEL= lines on loop devices) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_dom0_paths
	@echo ""
	@touch $@

$(ROOT_OK)/test_provision: $(B)/runbox $(B)/test_provision $(B)/swmtool-test \
    | $(ROOT_OK)
	@echo "=== Running provision dataplane test as root (real LUKS2) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_provision
	@echo ""
	@touch $@

# Each leg its own stamp, FAIL_ON_SKIP each: a leg that skips fails, and
# with it check-root, as a skip in the whole run did.
TA_ROOT_IN = $(B)/runbox $(TA_IN) $(B)/keys_open_disk $(B)/swmtool-test \
    $(B)/swmtool-nokey $(KERNEL_TREE)
TA_ROOT_OKS = $(TA_LEGS_ALL:%=$(ROOT_OK)/test_appliance-%)
$(ROOT_OK)/test_appliance: $(TA_ROOT_OKS)
	@touch $@
$(TA_ROOT_OKS): $(ROOT_OK)/test_appliance-%: $(TA_ROOT_IN) | $(ROOT_OK)
	@echo "=== Running appliance lay-down test's $* leg as root (swmtool install, loop) ==="
	@$(BOX) env FAIL_ON_SKIP=1 TA_LEGS=$* $(B)/test_appliance
	@echo ""
	@touch $@
TA_ROOT_CHECKS = $(TA_LEGS_ALL:%=check-ta-root-%)
check-ta-root: $(TA_ROOT_CHECKS)
$(TA_ROOT_CHECKS): check-ta-root-%: $(TA_ROOT_IN)
	@echo "=== Running appliance lay-down test's $* leg as root ==="
	@$(BOX) env FAIL_ON_SKIP=1 TA_LEGS=$* $(B)/test_appliance

$(ROOT_OK)/test_monitor_keys: $(B)/runbox $(B)/test_monitor_keys | $(ROOT_OK)
	@echo "=== Running monitor_keys tests as root (a foreign owner) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_monitor_keys
	@echo ""
	@touch $@

$(ROOT_OK)/test_async_alerts: $(B)/runbox test_async_alerts.sh tally.sh \
    $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/scrotwmd/scrotwmd \
    | $(ROOT_OK)
	@echo "=== Running the async channel end to end as root ==="
	@$(BOXU) env FAIL_ON_SKIP=1 sh test_async_alerts.sh \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@echo ""
	@touch $@

$(ROOT_OK)/test_guru_band: $(B)/runbox $(B)/test_guru_band \
    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region $(B)/wl_test_client \
    $(B)/wl_lock_client \
    $(BUILDDIR)/bin/scrotwmd/scrotwmd | $(ROOT_OK)
	@echo "=== Running the guru's dead end as root (a test fstab) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_guru_band \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region -r
	@echo ""
	@touch $@

$(ROOT_OK)/dom0_panels: $(B)/test_guru_band $(BUILDDIR)/bin/swm-wl/swm-wl \
    $(B)/ppm_region $(B)/wl_test_client \
    $(B)/wl_lock_client $(BUILDDIR)/bin/scrotwmd/scrotwmd \
    $(wildcard $(MUSLTREE)/bin/swm-wl/dom0/swm-wl) | $(ROOT_OK)
	@echo "=== Running the dom0 panels (the musl dom0 swm-wl, as a user) ==="
	@env FAIL_ON_SKIP=1 $(B)/test_guru_band \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region \
	    -p $(MUSLTREE)/bin/swm-wl/dom0/swm-wl
	@echo ""
	@touch $@

$(ROOT_OK)/dom0_panels_root: $(B)/runbox $(B)/test_guru_band \
    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region $(B)/wl_test_client \
    $(B)/wl_lock_client \
    $(BUILDDIR)/bin/scrotwmd/scrotwmd \
    $(wildcard $(MUSLTREE)/bin/swm-wl/dom0/swm-wl) | $(ROOT_OK)
	@echo "=== Running the dom0 panels as root (the musl dom0 swm-wl, its monitor) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(B)/test_guru_band \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region \
	    -P $(MUSLTREE)/bin/swm-wl/dom0/swm-wl
	@echo ""
	@touch $@

# The agent, as the musl swm-wl, the top Makefile's, made after the
# tools (TOOLS_ONLY): a prerequisite once made.
$(ROOT_OK)/test_dom0_noexec: $(B)/runbox test_dom0_noexec.sh musl_dom0.sh \
    tally.sh $(B)/test_session_ns \
    $(wildcard $(BUILDDIR)/agent/scrotwmd $(MUSLTREE)/bin/swm-wl/dom0/swm-wl) \
    | $(ROOT_OK)
	@echo "=== Running dom0 noexec as root (a container on a noexec disk) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(if $(MUSLROOT),MUSLROOT=$(MUSLROOT)) \
	    sh test_dom0_noexec.sh $(B)/test_session_ns
	@echo ""
	@touch $@

$(ROOT_OK)/test_dom0_pid1: $(B)/runbox test_dom0_pid1.sh musl_dom0.sh tally.sh \
    $(wildcard $(MUSLTREE)/bin/swm-wl/dom0/swm-wl) | $(ROOT_OK)
	@echo "=== Running the dom0 as PID 1, headless (it runs no program) ==="
	@$(BOX) env FAIL_ON_SKIP=1 $(if $(MUSLROOT),MUSLROOT=$(MUSLROOT)) \
	    sh test_dom0_pid1.sh
	@echo ""
	@touch $@

SEAT_CHECK = $(B)/test_seat $(B)/test_seat_live

# Seat integration: the monitor serving a real libseat client.
# Needs root (the monitor is root) and stops the system seat manager
# for the duration, so it is not part of plain check.
check-seat: $(SEAT_CHECK) $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo "=== Running seat tests (requires sudo) ==="
	@$(HOST) sh test_seat_monitor.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""

# A root in the store carries its .old_root: the launcher makes none.
check-ns: $(NS_TESTS)
	@echo "=== Running namespace security tests (requires sudo) ==="
	@if [ -d "$(ROOTFS)/bin" ]; then \
		sudo -n mkdir -p -m 0755 "$(ROOTFS)/.old_root"; \
		sudo -n cp -f $(B)/ns_verifier "$(ROOTFS)/bin/ns_verifier"; \
	fi
	@$(HOST) sudo $(B)/test_ns_security $(ROOTFS)
	@echo ""
	@echo "=== Running the gpu container's render node group (requires sudo) ==="
	@$(HOST) sh test_gpu_group.sh $(B)/test_launch_app $(ROOTFS)
	@echo ""

clean:
	rm -f $(TESTS) $(BUS_TESTS) $(SESSION_TESTS) $(SCROTWMD_TESTS) $(ISOLATION_TESTS) \
		$(E2E_TESTS) $(NS_TESTS) $(VMM_TESTS) $(B)/test_vmm_halt $(B)/test_vmm_load $(B)/vm_wire_test $(B)/test_signify \
		$(B)/wl_test_client $(B)/wl_testapp $(B)/x11_test_client $(B)/netprobe $(B)/*.tmp \
		$(B)/secprobe $(B)/ignore_term $(B)/hup_probe $(B)/garbage_session $(B)/linger_session \
		$(B)/lying_session \
		$(B)/ppm_region $(B)/dmcrypt_luks_probe $(B)/keys_data_key_file \
		$(B)/keys_open_disk $(B)/handoff_scan $(B)/test_vm_switch \
		$(B)/xdg-shell-protocol.h $(B)/xdg-shell-protocol.c \
		$(B)/wlr-layer-shell-unstable-v1-client.h $(B)/wlr-layer-shell-unstable-v1-protocol.c \
		$(B)/xdg-activation-v1-client.h $(B)/xdg-activation-v1-protocol.c \
		$(B)/xdg-decoration-unstable-v1-client.h $(B)/xdg-decoration-unstable-v1-protocol.c
	rm -rf $(COVER) $(B)/fuzz_check

.PHONY: check-ta check-ta-root check-ta-pr check-ta-root-pr $(TA_CHECKS) $(TA_ROOT_CHECKS) netplace-vm check-months check-gfxvm-fuzz check-mon-flood check-tsan vmm-brk vmm-pcitest ada-probes measure-volume measure-files nested-handoff check-build check-clean suite-trees appliance-tools check-keys check-session check-installer swmtool-test swmtool-nokey swmtool-proof check-seat check-root check-musl-vmm all check check-x11 check-wl check-e2e check-compositor-e2e check-x11-e2e check-container check-ns check-vm check-vm-cold check-backup-vm check-vm-dmabuf check-vm-switch check-vm-switch-nics check-sleep-resume check-power-off check-template-end check-stub check-hostboot kvm-tests fuzz fuzz-check cover bench-vnet bench-trunk clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
