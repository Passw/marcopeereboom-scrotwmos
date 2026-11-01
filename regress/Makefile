# Tests for scrotwmos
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
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -g -fno-omit-frame-pointer
CFLAGS += -I..
LDFLAGS += -Wl,--gc-sections -Wl,-z,now

# The invoking desktop's spectrwm variables must not reach a test: with
# SWM_STARTED set swm-x11 reads its start as a re-exec and skips every
# autorun (its restart marker crosses the exec in the environment, so a
# WM started inside a desktop inherits it), and LD_PRELOAD loads
# libswmhack into what is under test (tally.sh drops them for a suite
# run by hand).  swm-wl reads neither; test_win_free sets the marker to
# prove it.
unexport SWM_STARTED SWM_RESTART LD_PRELOAD

# Absolute, as the top Makefile passes it: a dependency file (-MMD)
# names its target as make names it, run from here or from the top.
BUILDDIR ?= ../build
override BUILDDIR := $(abspath $(BUILDDIR))
B = $(BUILDDIR)/regress
RO = $(B)/obj

WL_CFLAGS = $(shell pkg-config --cflags wayland-client 2>/dev/null)
WL_LIBS = $(shell pkg-config --libs wayland-client 2>/dev/null)

LIBSWM = $(BUILDDIR)/lib/libswm/libswm.a
LIBBUS = $(BUILDDIR)/lib/libbus/libbus.a
LIBSESSION = $(BUILDDIR)/lib/libsession/libsession.a
LIBCOMPAT = $(BUILDDIR)/lib/libcompat/libcompat.a
LIBKEYS = $(BUILDDIR)/lib/libkeys/libkeys.a
COMPAT = -L$(BUILDDIR)/lib/libcompat -lcompat

TESTS = $(B)/test_libswm $(B)/test_e2elib $(B)/test_safe_text $(B)/test_panel_gate $(B)/test_f11_screen \
	$(B)/test_alert $(B)/test_mon_hang $(B)/test_mon_scrub \
	$(B)/test_gpu_rom \
	$(B)/test_frame_copy \
	$(B)/test_vm_d0 \
	$(B)/test_gpu_cfg $(B)/test_fbuf \
	$(B)/test_vm_frames \
	$(B)/test_frame_give \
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
	$(B)/test_disk $(B)/test_execute $(B)/test_keys $(B)/test_keys_place $(B)/test_firmware \
	$(B)/test_media_key
BUS_TESTS = $(B)/test_bus_msg $(B)/test_bus_conn
SESSION_TESTS = $(B)/test_session $(B)/test_dom0_paths $(B)/test_driver $(B)/test_helper_wire $(B)/test_seat $(B)/test_net_tap $(B)/test_net_nat $(B)/test_net_router $(B)/test_net_isolation $(B)/test_net_dns $(B)/test_net_time $(B)/test_swap_part $(B)/test_swm_ntp $(B)/test_net_uplink $(B)/test_net_switch $(B)/test_net_trunk $(B)/test_mon_sync $(B)/test_mon_async $(B)/test_mon_gfx $(B)/test_mon_gfxvm $(B)/test_mon_screen $(B)/test_mon_log $(B)/test_mon_points $(B)/test_mon_tm $(B)/test_libtt $(B)/test_mon_place_wire $(B)/test_backup_place $(B)/test_backup_wire $(B)/test_points_root $(B)/test_libtt_root $(B)/test_net_dhcp $(B)/test_dmcrypt $(B)/test_monitor_keys $(B)/test_provision $(B)/test_appliance $(B)/test_appliance_release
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
VMM_TESTS = $(B)/test_virtqueue $(B)/test_vgpu $(B)/test_vgfx $(B)/test_vgfx_i915 $(B)/test_vgfx_vkr $(B)/test_vgfx_vkr_gfxvm $(B)/test_vgfx_anv $(B)/test_vcon $(B)/test_vmm_serial $(B)/test_vblk $(B)/test_vballoon $(B)/test_vnet $(B)/test_vgfx_trunk $(B)/test_gfxvm_agent $(B)/test_gfxvm_map $(B)/test_vfs_fuse $(B)/test_virtio_fs $(B)/test_acpi $(B)/test_pci $(B)/test_vrng $(B)/test_sha256 $(B)/test_seccomp $(B)/test_vmm_fb $(B)/test_fb_cmdline $(B)/test_resolv $(B)/test_count $(B)/test_modules $(B)/test_osrelease $(B)/test_vmm_brk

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

# -D_GNU_SOURCE: asprintf(3) behind ALLOCSTR in swm_internal.h, which
# these include; see lib/libswm/Makefile.  A key name resolves through the
# compositor's own lookup (bin/swm-wl/keysym.c), not a stub.
KEYSYM =	../bin/swm-wl/keysym.c $(shell pkg-config --cflags --libs xkbcommon)
$(B)/test_safe_text: test_safe_text.c $(RO)/tally.o ../lib/libswm/safe_text.c ../lib/libswm/safe_text.h | $(B)
	$(CC) $(CFLAGS) -I.. -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_safe_text.c $(RO)/tally.o ../lib/libswm/safe_text.c

# The dom0's alert codes, against doc/installing.md's table.
$(B)/test_alert: test_alert.c $(RO)/tally.o ../lib/libsession/alert.c ../lib/libsession/alert.h | $(B)
	$(CC) $(CFLAGS) -I.. -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_alert.c $(RO)/tally.o ../lib/libsession/alert.c

# Copy mode's read that never waits (bin/scrotwmd/frame_copy.c), on
# fake GL: no GL, no wlroots.
$(B)/test_frame_copy: test_frame_copy.c $(RO)/tally.o ../bin/scrotwmd/frame_copy.c \
    ../bin/scrotwmd/frame_copy.h | $(B)
	$(CC) $(CFLAGS) -I.. -fsanitize=undefined -fsanitize-trap=undefined \
		$(LDFLAGS) -o $@ test_frame_copy.c $(RO)/tally.o ../bin/scrotwmd/frame_copy.c

# A held GPU's ROM record and note (doc/design-gpu-handoff.md).
$(B)/test_gpu_rom: test_gpu_rom.c $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -I.. $(LDFLAGS) -o $@ test_gpu_rom.c $(RO)/tally.o \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

# The monitor's hand-off of a held GPU (doc/design-gpu-handoff.md): its
# cycle on a fake sysroot, clock and children.
$(B)/test_mon_scrub: test_mon_scrub.c $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -I.. $(LDFLAGS) -o $@ test_mon_scrub.c $(RO)/tally.o \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

# GPU hang blame's parser and join on the fixture records in mon_hang/,
# and its owner map on a fake proc tree.
$(B)/test_mon_hang: test_mon_hang.c $(RO)/tally.o ../lib/libsession/mon_hang.c \
    ../lib/libsession/session.h \
    ../lib/libsession/mon_hang.h | $(B)
	$(CC) $(CFLAGS) -I.. -DREGRESS_DIR=\"$(CURDIR)\" -fsanitize=undefined \
		-fsanitize-trap=undefined $(LDFLAGS) -o $@ test_mon_hang.c $(RO)/tally.o \
		../lib/libsession/mon_hang.c

# dom0's frame buffers: the checks on real descriptors, the
# rate, the state table; dom0's layout and its make, against
# iris's through GBM on this box's i915; under UBSan, trapping.
$(B)/test_fbuf: test_fbuf.c $(RO)/tally.o ../bin/swm-wl/wl_fbuf.c ../bin/swm-wl/wl_fbuf.h | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I.. $$(pkg-config --cflags libdrm gbm) \
	    -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ \
	    test_fbuf.c $(RO)/tally.o ../bin/swm-wl/wl_fbuf.c $$(pkg-config --libs gbm libdrm)

# dom0's end of a VM's frame channel (wl_fchan.c), on a fake channel;
# swm_frame_clip from libswm.
$(B)/test_vm_frames: test_vm_frames.c $(RO)/tally.o ../bin/swm-wl/wl_fchan.c ../lib/libsession/net_rec.c ../bin/swm-wl/wl_fchan.h ../bin/swm-wl/wl_fbuf.c ../bin/swm-wl/wl_fbuf.h ../vmm/vgpu_frame.h $(LIBSWM) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I.. $$(pkg-config --cflags libdrm) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_vm_frames.c $(RO)/tally.o ../bin/swm-wl/wl_fchan.c ../lib/libsession/net_rec.c ../bin/swm-wl/wl_fbuf.c $(LIBSWM) $$(pkg-config --libs libdrm)

# What a container's scrotwmd keeps of the buffers dom0 gives
# (frame_give.c), each buffer a pipe.
$(B)/test_frame_give: test_frame_give.c $(RO)/tally.o ../bin/scrotwmd/frame_give.c ../bin/scrotwmd/frame_give.h $(LIBBUS) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I.. -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_frame_give.c $(RO)/tally.o ../bin/scrotwmd/frame_give.c -L$(BUILDDIR)/lib/libbus -lbus

# A VM's scrotwmd sending its frames as dma-bufs (guest_frame.c), on
# fakes of the guest's DRM: libdrm's calls are the test's own, so no
# -ldrm.
$(B)/test_guest_frame: test_guest_frame.c $(RO)/tally.o ../bin/scrotwmd/guest_frame.c ../bin/scrotwmd/guest_frame.h | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I.. $(shell pkg-config --cflags libdrm) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_guest_frame.c $(RO)/tally.o ../bin/scrotwmd/guest_frame.c

# A VM's GPU path and PID 1's render node (guest_gpu.c), on fakes of
# the guest's DRM, of fstat, which says a file of the fake /dev/dri is
# a device, and of fchmodat2 and fchownat, which record what PID 1 asks
# of a node an unprivileged test cannot give away: libdrm's calls and
# guest_say are the test's own.
$(B)/test_vm_d0: test_vm_d0.c $(RO)/tally.o vm_d0_strip.c vm_d0.h | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined \
	    $(LDFLAGS) -o $@ test_vm_d0.c $(RO)/tally.o \
	    vm_d0_strip.c

$(B)/test_guest_gpu: test_guest_gpu.c $(RO)/tally.o ../bin/scrotwmd/guest_gpu.c ../bin/scrotwmd/guest_gpu.h | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I.. $(shell pkg-config --cflags libdrm) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ -Wl,--wrap=fstat,--wrap=syscall,--wrap=fchownat test_guest_gpu.c $(RO)/tally.o ../bin/scrotwmd/guest_gpu.c

# Which card0 takes PID 1's frames (ggpu_fb_card), on a fake DRM.
$(B)/test_guest_fb: test_guest_fb.c $(RO)/tally.o ../bin/scrotwmd/guest_gpu.c ../bin/scrotwmd/guest_gpu.h | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I.. $(shell pkg-config --cflags libdrm) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_guest_fb.c $(RO)/tally.o ../bin/scrotwmd/guest_gpu.c

# PID 1's overlay of the guest's Mesa (guest_mesa.c), on a fake initramfs
# and fake roots, each a tmpfs of a user and mount namespace of the
# test's own: libdrm's calls and guest_say are the test's own.
$(B)/test_guest_mesa: test_guest_mesa.c $(RO)/tally.o ../bin/scrotwmd/guest_mesa.c \
    ../bin/scrotwmd/guest_mesa.h ../bin/scrotwmd/guest_gpu.c \
    ../bin/scrotwmd/guest_gpu.h | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I.. $(shell pkg-config --cflags libdrm) \
	    -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ \
	    test_guest_mesa.c $(RO)/tally.o ../bin/scrotwmd/guest_mesa.c \
	    ../bin/scrotwmd/guest_gpu.c

# PID 1's part of NVIDIA's stack (guest_nv.c), on a fake proc
# and fake roots; its device files made only as root.
$(B)/test_guest_nvver: test_guest_nvver.c $(RO)/tally.o ../bin/scrotwmd/guest_nv.c \
    ../bin/scrotwmd/guest_nv.h $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I.. -fsanitize=undefined \
	    -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_guest_nvver.c $(RO)/tally.o \
	    ../bin/scrotwmd/guest_nv.c $(COMPAT)

# The gate's config reader under UBSan, trapping: no read past its buffer.
$(B)/test_gpu_cfg: test_gpu_cfg.c $(RO)/tally.o ../lib/libsession/gpu.c ../lib/libsession/gpu.h ../lib/libsession/sysfs.c ../lib/libsession/beneath.c $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -I.. -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ -Wl,--wrap=pread test_gpu_cfg.c $(RO)/tally.o ../lib/libsession/gpu.c ../lib/libsession/sysfs.c ../lib/libsession/beneath.c $(COMPAT)


# The guru's set: what waits to be shown, what goes when it is full.
$(B)/test_guru_set: test_guru_set.c $(RO)/tally.o ../bin/swm-wl/guru_set.c ../bin/swm-wl/guru_set.h ../lib/libsession/alert.c $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_guru_set.c $(RO)/tally.o ../bin/swm-wl/guru_set.c ../lib/libsession/alert.c $(COMPAT)

$(B)/test_libswm: test_libswm.c stubs.c ../bin/swm-wl/keysym.c $(LIBSWM) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_libswm.c stubs.c $(LIBSWM) $(COMPAT) $(KEYSYM)

# Loads a configuration the way the compositor does (test_appliance).
$(B)/conf_check: conf_check.c stubs.c ../bin/swm-wl/keysym.c $(LIBSWM) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ conf_check.c stubs.c $(LIBSWM) $(COMPAT) $(KEYSYM)

# The config-idiom lexer, linked against conflex.c alone — no libswm, no
# compositor.  The short link line is the standing proof of the split.
$(B)/test_conflex: test_conflex.c $(RO)/tally.o ../lib/libswm/conflex.c ../lib/libswm/conflex.h ../lib/libcompat/fparseln.c ../lib/libcompat/fparseln.h | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_conflex.c $(RO)/tally.o ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c

# The install answer-file parser, on answer.c + the shared lexer alone —
# no compositor, no libswm archive.
$(B)/test_answer: test_answer.c $(RO)/tally.o ../installer/answer.c ../lib/libswm/conflex.c ../installer/install.h ../lib/libswm/conflex.h ../lib/libcompat/fparseln.c ../lib/libcompat/fparseln.h | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_answer.c $(RO)/tally.o ../installer/answer.c ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c

# The install plan, a pure function of answer + disk: computed and
# checked with no disk touched.  Links plan.c + answer.c + conflex.c.
$(B)/test_plan: test_plan.c $(RO)/tally.o ../installer/plan.c ../installer/answer.c ../lib/libswm/conflex.c ../installer/install.h ../lib/libswm/conflex.h ../lib/libcompat/fparseln.c ../lib/libcompat/fparseln.h | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_plan.c $(RO)/tally.o ../installer/plan.c ../installer/answer.c ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c

# Disk selection against a fixture /sys/block.  Links disk.c alone.
$(B)/test_disk: test_disk.c $(RO)/tally.o ../installer/disk.c ../installer/install.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_disk.c $(RO)/tally.o ../installer/disk.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# The plan executor's mechanics (write, exec, stop-on-fail, stdin), no
# disk.  Links execute.c (and plan.c for plan_free).
$(B)/test_execute: test_execute.c $(RO)/tally.o ../installer/execute.c ../installer/plan.c ../lib/libsession/session_rw.c ../lib/libsession/beneath.c ../installer/install.h $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_execute.c $(RO)/tally.o ../installer/execute.c ../installer/plan.c ../lib/libsession/session_rw.c ../lib/libsession/beneath.c $(COMPAT)

# The keys.wrap boot-crypto core, against libkeys (OpenBSD crypto).
$(B)/test_keys: test_keys.c $(RO)/tally.o $(LIBKEYS) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_keys.c $(RO)/tally.o $(LIBKEYS)

$(B)/test_keys_place: test_keys_place.c $(RO)/tally.o $(LIBKEYS) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_keys_place.c $(RO)/tally.o $(LIBKEYS)

$(B)/test_bus_msg: test_bus_msg.c $(RO)/tally.o $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_bus_msg.c $(RO)/tally.o -L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

# The compositors' wlroots log sink, against the host's wlroots.
WLR_CFLAGS = $(shell pkg-config --cflags wlroots-0.20 2>/dev/null) -D_GNU_SOURCE \
	-DWLR_USE_UNSTABLE
WLR_LIBS = $(shell pkg-config --libs wlroots-0.20 2>/dev/null)
# The screen itself, run on this box's render node as dom0
# drives it; GBM for its dma-buf source.
$(B)/test_screen: test_screen.c $(RO)/tally.o $(LIBBUS) $(LIBCOMPAT) \
    $(BUILDDIR)/bin/scrotwmd/swm-screen | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $$(pkg-config --cflags gbm) $(LDFLAGS) \
	    -o $@ test_screen.c $(RO)/tally.o -L$(BUILDDIR)/lib/libbus -lbus $(COMPAT) \
	    $$(pkg-config --libs gbm)

# The screen's scene executor on wlroots' pixman renderer.
$(B)/test_screen_draw: test_screen_draw.c $(RO)/tally.o ../bin/scrotwmd/screen_draw.c \
    ../bin/scrotwmd/screen_draw.h $(LIBBUS) | $(B)
	$(CC) $(CFLAGS) $(WLR_CFLAGS) $(LDFLAGS) -o $@ test_screen_draw.c $(RO)/tally.o \
		../bin/scrotwmd/screen_draw.c -L$(BUILDDIR)/lib/libbus -lbus \
		$(WLR_LIBS) $$(pkg-config --libs wayland-server pixman-1)

# The desktop tree walked into SCENE , against wlroots'
# own scene on a headless output, drawn by the screen's executor.
$(B)/test_wl_scene: test_wl_scene.c $(RO)/tally.o ../bin/swm-wl/wl_scene.c \
    ../bin/swm-wl/wl_scene.h ../bin/scrotwmd/screen_draw.c \
    ../bin/scrotwmd/screen_draw.h $(LIBBUS) | $(B)
	$(CC) $(CFLAGS) $(WLR_CFLAGS) $(LDFLAGS) -o $@ test_wl_scene.c $(RO)/tally.o \
		../bin/swm-wl/wl_scene.c ../bin/scrotwmd/screen_draw.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(WLR_LIBS) \
		$$(pkg-config --libs wayland-server pixman-1 libdrm) -lm

# dom0's link to the screen VM: wl_screen.c with
# its frame state (wl_fbuf.c, wl_fchan.c), a fake screen, a fake
# vmm-gfx and a fake output; the frames on this box's i915 render node.
$(B)/test_wl_screen: test_wl_screen.c $(RO)/tally.o ../bin/swm-wl/wl_screen.c \
    ../bin/swm-wl/wl_screen.h ../bin/swm-wl/wl_scene.c \
    ../bin/swm-wl/wl_scene.h ../bin/swm-wl/wl_import.c \
    ../bin/swm-wl/wl_import.h ../bin/swm-wl/wl_fbuf.c \
    ../bin/swm-wl/wl_fbuf.h ../bin/swm-wl/wl_fchan.c ../bin/swm-wl/wl_log.c \
    ../bin/swm-wl/wl_fchan.h ../bin/swm-wl/wl_dmabuf.c \
    ../bin/swm-wl/wl_dmabuf.h ../vmm/vgpu_frame.h ../lib/libsession/net_rec.c \
    $(LIBBUS) | $(B)
	$(CC) $(CFLAGS) $(WLR_CFLAGS) $$(pkg-config --cflags libdrm) \
		$(LDFLAGS) -o $@ test_wl_screen.c $(RO)/tally.o ../bin/swm-wl/wl_screen.c \
		../bin/swm-wl/wl_scene.c ../bin/swm-wl/wl_import.c \
		../bin/swm-wl/wl_fbuf.c ../bin/swm-wl/wl_fchan.c \
		../bin/swm-wl/wl_log.c \
		../bin/swm-wl/wl_dmabuf.c ../lib/libsession/net_rec.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(WLR_LIBS) \
		$$(pkg-config --libs wayland-server pixman-1 libdrm) -lm

$(B)/test_wl_log: test_wl_log.c $(RO)/tally.o ../bin/swm-wl/wl_log.c ../bin/swm-wl/wl_log.h | $(B)
	$(CC) $(CFLAGS) $(WLR_CFLAGS) $(LDFLAGS) -o $@ test_wl_log.c $(RO)/tally.o \
		../bin/swm-wl/wl_log.c $(WLR_LIBS)

$(B)/test_bus_conn: test_bus_conn.c $(RO)/tally.o $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_bus_conn.c $(RO)/tally.o -L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

$(B)/test_session: test_session.c fail_on.h $(B)/ignore_term $(B)/vmjail_probe $(B)/gfxjail_probe $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_session.c -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

$(B)/test_driver: test_driver.c $(RO)/tally.o $(B)/ignore_term $(LIBSESSION) $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_driver.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession -L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

# Links libkeys too: privsep_screen_verify pulls in the monitor (privsep.o),
# which holds the world master through libkeys.
$(B)/test_helper_wire: test_helper_wire.c $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -DSWMTOOL_TEST='"$(abspath $(B))/swmtool-test"' -DSWMTOOL_NOKEY='"$(abspath $(B))/swmtool-nokey"' $(LDFLAGS) -o $@ test_helper_wire.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

$(B)/test_net_tap: test_net_tap.c $(RO)/tally.o $(LIBSESSION) $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_net_tap.c $(RO)/tally.o \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

$(B)/test_net_dns: test_net_dns.c $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_net_dns.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# net_time.c linked in, not from the library, so --wrap reaches the
# calls a row makes fail.
TIME_WRAP = -Wl,--wrap=mkdirat,--wrap=fstat,--wrap=read,--wrap=fchmod,--wrap=write,--wrap=fsync
$(B)/test_net_time: test_net_time.c $(RO)/tally.o ../lib/libsession/net_time.c ../lib/libsession/net_time.h ../lib/libsession/beneath.c | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) $(TIME_WRAP) -o $@ test_net_time.c $(RO)/tally.o ../lib/libsession/net_time.c ../lib/libsession/beneath.c

# The appliance's swap: its header and its partition, no root.
$(B)/test_swap_part: test_swap_part.c $(RO)/tally.o ../lib/libsession/swap_part.c ../lib/libsession/swap_part.h ../lib/libsession/sysfs.c ../lib/libsession/sysfs.h ../lib/libsession/beneath.c | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_swap_part.c $(RO)/tally.o ../lib/libsession/swap_part.c ../lib/libsession/sysfs.c ../lib/libsession/beneath.c

$(B)/test_net_nat: test_net_nat.c $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_net_nat.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

$(B)/test_net_router: test_net_router.c $(RO)/tally.o $(RO)/e2e.o net_world.c net_world.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_net_router.c $(RO)/tally.o $(RO)/e2e.o net_world.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# The dataplane isolation test (root): net_nat's ruleset in packets.
$(B)/test_net_isolation: test_net_isolation.c $(RO)/e2e.o net_world.c net_world.h $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_net_isolation.c $(RO)/e2e.o net_world.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

$(B)/test_e2elib: test_e2elib.c $(RO)/e2e.o $(RO)/tally.o vmsw_re.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_e2elib.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

$(B)/test_net_uplink: test_net_uplink.c $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_net_uplink.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# The switch core built in from source, as its one caller (the VMM)
# will build it, trapping on undefined behavior: aarch64 divides by zero
# quietly, and x86_64, where the switch runs, does not.
$(B)/test_net_switch: test_net_switch.c $(RO)/tally.o fail_on.h ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../lib/libsession/net_switch.h ../lib/libsession/privsep.h | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_net_switch.c $(RO)/tally.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c

# The trunk's book against a socketpair trunk end, trapping on undefined
# behavior as the switch core's test does.
$(B)/test_net_trunk: test_net_trunk.c $(RO)/tally.o ../lib/libsession/net_trunk.c ../lib/libsession/net_trunk.h ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../lib/libsession/net_switch.h $(LIBSESSION) $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_net_trunk.c $(RO)/tally.o ../lib/libsession/net_trunk.c $(LIBSESSION) $(LIBBUS) $(LIBCOMPAT)

# The sync channel's records and the relay's rules, as the monitor
# and the compositor take them.
$(B)/test_mon_sync: test_mon_sync.c $(RO)/tally.o ../lib/libsession/mon_sync.c ../lib/libsession/mon_sync.h ../lib/libsession/net_relay.c ../lib/libsession/net_relay.h $(LIBSESSION) $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_mon_sync.c $(RO)/tally.o \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

# The async channel: its pair, its record, the monitor's drop and count,
# the compositor's read.
# A VM's vmm-gfx: its start, its end pipe, its reap and its alert, on a
# fake launch.
$(B)/test_mon_log: test_mon_log.c $(RO)/tally.o ../lib/libsession/mon_log.c ../lib/libsession/mon_log.h $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_mon_log.c $(RO)/tally.o \
		../lib/libsession/mon_log.c $(COMPAT)

$(B)/test_mon_tm: test_mon_tm.c $(RO)/tally.o ../lib/libsession/mon_tm.c ../lib/libsession/mon_tm.h ../lib/libsession/mon_points.c ../lib/libsession/dmcrypt.c ../lib/libsession/sysfs.c ../lib/libsession/beneath.c $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_mon_tm.c $(RO)/tally.o \
		../lib/libsession/mon_tm.c ../lib/libsession/mon_points.c ../lib/libsession/dmcrypt.c ../lib/libsession/sysfs.c ../lib/libsession/beneath.c $(LIBKEYS) $(COMPAT)

$(B)/test_mon_points: test_mon_points.c ../lib/libsession/mon_points.c ../lib/libsession/mon_points.h ../lib/libsession/dmcrypt.c $(RO)/tally.o $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_mon_points.c \
		../lib/libsession/mon_points.c ../lib/libsession/dmcrypt.c $(RO)/tally.o $(COMPAT)

# The backup VM's place work, on the host (bin/swm-backup/place.c).
$(B)/test_backup_place: test_backup_place.c ../bin/swm-backup/place.c ../bin/swm-backup/place.h ../vmm/backup_wire.h ../lib/libsession/mon_points.c ../lib/libsession/mon_points.h ../lib/libsession/dmcrypt.c ../lib/libsession/beneath.c ../lib/libsession/beneath.h $(RO)/tally.o $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_backup_place.c \
		../bin/swm-backup/place.c ../lib/libsession/mon_points.c ../lib/libsession/dmcrypt.c ../lib/libsession/beneath.c $(RO)/tally.o $(COMPAT)

# The backup VM's wire parsed at both ends, on the host: the agent's
# command loop (bin/swm-backup/serve.c) and dom0's (backup_vm.c).
$(B)/test_backup_wire: test_backup_wire.c $(RO)/tally.o ../bin/swm-backup/serve.c ../bin/swm-backup/serve.h ../bin/swm-backup/place.c ../bin/swm-backup/place.h ../vmm/backup_wire.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -pthread $(LDFLAGS) -o $@ test_backup_wire.c $(RO)/tally.o \
		../bin/swm-backup/serve.c ../bin/swm-backup/place.c \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

# The backup VM booted (make check-backup-vm): dom0's end of its bus.
$(B)/test_backup_vm: test_backup_vm.c ../vmm/backup_wire.h $(RO)/e2e.o $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_backup_vm.c \
		$(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

# swmtool place list and open on the backup VM (make check-backup-vm).
$(B)/test_place_tool: test_place_tool.c netplace.c netplace.h $(RO)/e2e.o $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_place_tool.c \
		netplace.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) \
		$(COMPAT)

# libtt's homes kept apart, through its API, a fake host (make test).
$(B)/test_libtt: test_libtt.c $(RO)/tally.o libtt_host.c libtt_host.h ../lib/libtt/tt.c ../lib/libtt/tt.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_libtt.c $(RO)/tally.o \
		libtt_host.c -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) \
		$(COMPAT)

# Two homes' real points on a loop XFS, each opened in its session's
# namespace (check-root; doc/design-libtt.md, decision 2).
$(B)/test_libtt_root: test_libtt_root.c libtt_host.c libtt_host.h $(RO)/e2e.o $(RO)/tally.o ../lib/libtt/tt.c ../lib/libtt/tt.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_libtt_root.c \
		libtt_host.c $(RO)/e2e.o $(RO)/tally.o \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

# The copy child against an agent of the test's own (make test).
$(B)/test_mon_place_wire: test_mon_place_wire.c $(RO)/tally.o ../bin/swm-backup/place.c ../bin/swm-backup/place.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_mon_place_wire.c $(RO)/tally.o \
		../bin/swm-backup/place.c \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

# Time travel over months on a clock of its own (make check-months).
$(B)/test_months: test_months.c ../lib/libdigest/sha256.c $(RO)/e2e.o $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_months.c \
		../lib/libdigest/sha256.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession \
		$(LIBKEYS) $(COMPAT)

# The copy child's work on the backup VM (make check-backup-vm).
$(B)/test_mon_place: test_mon_place.c netplace.c netplace.h $(RO)/e2e.o $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_mon_place.c \
		netplace.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) \
		$(COMPAT)

$(B)/test_mon_gfx: test_mon_gfx.c $(RO)/tally.o ../lib/libsession/mon_gfx.c ../lib/libsession/mon_gfx.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_mon_gfx.c $(RO)/tally.o \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

$(B)/test_mon_screen: test_mon_screen.c $(RO)/tally.o ../lib/libsession/mon_screen.c ../lib/libsession/mon_screen.h ../lib/libsession/mon_gfx.c $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_mon_screen.c $(RO)/tally.o \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

$(B)/test_mon_gfxvm: test_mon_gfxvm.c $(RO)/tally.o ../lib/libsession/mon_gfxvm.c ../lib/libsession/mon_gfxvm.h ../vmm/vgpu_trunk.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_mon_gfxvm.c $(RO)/tally.o \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

$(B)/test_mon_async: test_mon_async.c $(RO)/tally.o fail_on.h ../lib/libsession/mon_async.c ../lib/libsession/mon_async.h ../lib/libsession/alert.c ../lib/libsession/alert.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -fsanitize=undefined -fsanitize-trap=undefined $(LDFLAGS) -o $@ test_mon_async.c $(RO)/tally.o \
		-L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# The dom0 DHCP client, built in: net_dhcp.c with SWM_DOM0_DHCP (the host
# libsession has the stubs), net_tap and seccomp from libsession.
$(B)/test_net_dhcp: test_net_dhcp.c $(RO)/tally.o ../lib/libsession/net_dhcp.c ../lib/libsession/net_dhcp.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -DSWM_DOM0_DHCP $(LDFLAGS) -o $@ test_net_dhcp.c $(RO)/tally.o ../lib/libsession/net_dhcp.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

$(B)/test_dmcrypt: test_dmcrypt.c $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_dmcrypt.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# libsession (mon_points): a home's point on a loop XFS (root).
$(B)/test_points_root: test_points_root.c $(RO)/e2e.o $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_points_root.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# LUKS2 interop probe: opens a cryptsetup-formatted image the dom0 way (ioctl-
# only, at the pinned offset with the volume key).  Driven by, and only useful
# with, scripts/appliance/verify-session-image-luks.sh (needs cryptsetup+root).
$(B)/dmcrypt_luks_probe: dmcrypt_luks_probe.c $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ dmcrypt_luks_probe.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# Derives keys_data_key(master, id) to a keyfile -- the production layer-2 key
# the installer feeds cryptsetup --volume-key-file and the compositor derives at
# launch.  Used by verify-session-image-luks.sh to prove the whole chain.
$(B)/keys_data_key_file: keys_data_key_file.c $(LIBKEYS) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ keys_data_key_file.c $(LIBKEYS)

# Recovers a test stick's swmdata disk key the stub's way (read-boot-log.sh).
$(B)/keys_open_disk: keys_open_disk.c ../lib/libsession/mon_points.c ../lib/libsession/mon_points.h ../lib/libsession/dmcrypt.c $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ keys_open_disk.c ../lib/libsession/mon_points.c ../lib/libsession/dmcrypt.c $(LIBKEYS) $(COMPAT)

# Counts the boot handoff's secrets in a qemu dump of guest RAM (the host
# boot test and verify-appliance-usb.sh).
# check-handoff's own programs (the top Makefile's nested builds): L1's
# /init, static, as L1's initramfs has no library to load; L2's /init,
# l2_idle, static, built by the top Makefile into L2's initramfs; mkrom
# makes the bochs-display's ROM on L0.  handoff_drive has gpu.c built
# again with the test rows (GPU_TEST_ROWS), linked ahead of
# libsession's own.
NB = $(B)/nested
NESTED_LIBS = $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT)
$(NB):
	mkdir -p $@
$(NB)/l2_idle: l2_idle.c | $(NB)
	$(CC) $(CFLAGS) -O2 $(LDFLAGS) -static -o $@ l2_idle.c
$(NB)/handoff_drive: handoff_drive.c ../lib/libsession/gpu.c $(NESTED_LIBS) \
    | $(NB)
	$(CC) $(CFLAGS) -O2 -DGPU_TEST_ROWS -DSWM_TEST_BUILD $(LDFLAGS) \
	    -static -o $@ handoff_drive.c ../lib/libsession/gpu.c \
	    $(NESTED_LIBS)
$(NB)/mkrom: mkrom.c | $(NB)
	$(CC) $(CFLAGS) -O2 $(LDFLAGS) -o $@ mkrom.c
nested-handoff: $(NB)/handoff_drive $(NB)/mkrom $(NB)/l2_idle

$(B)/handoff_scan: handoff_scan.c $(LIBKEYS) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ handoff_scan.c $(LIBKEYS)

# The dom0's path rules (fstab mount points, image labels): libsession.
$(B)/test_dom0_paths: test_dom0_paths.c $(RO)/tally.o ../lib/libsession/session.h ../lib/libsession/dom0_fstab.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_dom0_paths.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# The monitor's held-master module: links libsession + libkeys.
$(B)/test_monitor_keys: test_monitor_keys.c $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_monitor_keys.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

# The install-time world provisioning, opened the dom0 way: links the
# installer's provision.c (and execute.c, its run_cmd) with libkeys +
# libsession (dmcrypt).
$(B)/test_provision: test_provision.c ../installer/provision.c ../installer/execute.c ../installer/install.h ../installer/provision.h ../lib/libkeys/keys.h ../lib/libsession/session.h kernels_fixture.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B) swmtool-test
	$(CC) $(CFLAGS) -D_GNU_SOURCE -DSWMTOOL_TEST='"$(abspath $(B))/swmtool-test"' $(LDFLAGS) -o $@ test_provision.c ../installer/provision.c ../installer/execute.c -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

# The appliance lay-down: appliance.c over provision, the answer parser, the
# plan and the disk gates, built with the TEST release key (as the swmtool
# its root half runs is: swmtool-test, below); the release directory it
# makes is signed with that key by mkkeys -r.
include ../lib/libkeys/release.mk
# The TEST kernel key (regress/signify): swmtool-test's and these tests',
# which lay the kernels kernels_fixture.h makes and signs with it.
TEST_KERNEL_PUB = $(CURDIR)/signify/test-kernel.pub
APPLIANCE_KEY = -DAPPLIANCE_RELEASE_PK='$(TEST_RELEASE_PK)' \
	-DAPPLIANCE_KERNEL_PK='$(call signify_pk,$(TEST_KERNEL_PUB),0)'
# kernels.c's verifier and zstd, as swmtool links them: the vendored
# signify objects swmtool-test built, libzstd static.
APPLIANCE_SIG = ../lib/libsignify/verify.c \
	$(addprefix $(BUILDDIR)/installer/obj/sig_, crypto_api.o fe25519.o \
	sc25519.o mod_ge25519.o mod_ed25519.o sha512.o) \
	-Wl,-Bstatic -lzstd -Wl,-Bdynamic
APPLIANCE_TEST_KEY = $(APPLIANCE_KEY) -DAPPLIANCE_RELEASE_PK_IS_TEST
APPLIANCE_SRCS = ../installer/appliance.c ../installer/fill.c ../installer/kernels.c ../installer/upgrade.c ../installer/provision.c ../installer/execute.c ../installer/answer.c ../installer/plan.c ../installer/plan_gen.c ../installer/disk.c ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c
$(B)/test_appliance: test_appliance.c $(APPLIANCE_SRCS) ../installer/appliance.h ../installer/install.h ../installer/provision.h kernels_fixture.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B) $(B)/mkkeys $(B)/conf_check $(B)/xbps_standin $(B)/keys_open_disk swmtool-test swmtool-nokey
	$(CC) $(CFLAGS) $(APPLIANCE_TEST_KEY) -DREGRESS_DIR=\"$(CURDIR)\" -D_GNU_SOURCE $(LDFLAGS) -o $@ test_appliance.c $(APPLIANCE_SRCS) $(APPLIANCE_SIG) -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT) -lcrypt

$(B)/test_firmware: test_firmware.c $(RO)/tally.o ../installer/firmware.c ../lib/libsession/beneath.c ../lib/libsession/session_rw.c ../installer/execute.c ../installer/firmware.h ../installer/install.h $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_firmware.c $(RO)/tally.o ../installer/firmware.c ../lib/libsession/beneath.c ../lib/libsession/session_rw.c ../installer/execute.c $(LIBKEYS) $(COMPAT)

# The root's own xbps-install for swmtool add's legs: static, as a test
# world root has no libc of its own.
$(B)/xbps_standin: xbps_standin.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ xbps_standin.c

# The same file built with the TEST key's value and without its flag, as a
# release swmtool is: the slot configs a release lays down (no verifier
# probes, and they still parse), and no leg past them.
$(B)/test_appliance_release: test_appliance.c $(APPLIANCE_SRCS) ../installer/appliance.h ../installer/install.h ../installer/provision.h kernels_fixture.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B) $(B)/mkkeys $(B)/conf_check swmtool-test
	$(CC) $(CFLAGS) $(APPLIANCE_KEY) -DREGRESS_DIR=\"$(CURDIR)\" -D_GNU_SOURCE $(LDFLAGS) -o $@ test_appliance.c $(APPLIANCE_SRCS) $(APPLIANCE_SIG) -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT) -lcrypt

# Helpers for the dom0 DHCP wire test (test_net_dhcp_wire, root): the
# monitor side built in (SWM_DOM0_DHCP), and a scripted server.
$(B)/net_dhcp_run: net_dhcp_run.c ../lib/libsession/net_dhcp.c ../lib/libsession/net_dhcp.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -DSWM_DOM0_DHCP $(LDFLAGS) -o $@ net_dhcp_run.c ../lib/libsession/net_dhcp.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

$(B)/dhcp_serve: dhcp_serve.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ dhcp_serve.c

# The dom0 DHCP wire test (root): the two helpers above on a veth.  Named
# apart from test_net_dhcp, the parse and lease check (no root).
$(B)/test_net_dhcp_wire: test_net_dhcp_wire.c $(RO)/e2e.o $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_net_dhcp_wire.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# 4c-2 on a wire, in C (root): the engine told the link came up again,
# dhcp_serve its server; the monitor side built in, as test_net_dhcp.
$(B)/test_dhcp_link: test_dhcp_link.c e2e.c e2e.h ../lib/libsession/net_dhcp.c ../lib/libsession/net_dhcp.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -DSWM_DOM0_DHCP $(LDFLAGS) -o $@ test_dhcp_link.c e2e.c ../lib/libsession/net_dhcp.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# swm-ntp's own code, against the objects make swm-ntp built; the
# kernel's calls stubbed by --wrap (test_swm_ntp.c says which).
NTP_OBJ = $(BUILDDIR)/bin/swm-ntp
NTP_OBJS = $(NTP_OBJ)/swm_ntp.o $(NTP_OBJ)/compat.o $(NTP_OBJ)/pledge.o \
	$(NTP_OBJ)/v_config.o $(NTP_OBJ)/v_log.o $(NTP_OBJ)/v_imsg.o \
	$(NTP_OBJ)/v_imsg-buffer.o
NTP_CFLAGS = -D_GNU_SOURCE -I../bin/swm-ntp -I../bin/swm-ntp/compat -I../bin/swm-ntp/VENDOR \
	-include ../bin/swm-ntp/compat/compat.h
NTP_WRAP = -Wl,--wrap=ioctl,--wrap=open,--wrap=adjtimex,--wrap=clock_gettime \
	-Wl,--wrap=gettimeofday,--wrap=readlink,--wrap=pipe2,--wrap=calloc,--wrap=strdup \
	-Wl,--wrap=session_caps_drop_phase2
$(B)/test_swm_ntp: test_swm_ntp.c $(RO)/tally.o $(NTP_OBJS) $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(NTP_CFLAGS) $(LDFLAGS) $(NTP_WRAP) -o $@ test_swm_ntp.c $(RO)/tally.o \
		$(NTP_OBJS) -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# The time server past the net VM's uplink: its clock and an offset.
$(B)/ntp_serve: ntp_serve.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ ntp_serve.c

# swm-ntp started as the net VM's PID 1 starts it (test_swm_ntp_live.sh).
$(B)/ntp_launch: ntp_launch.c $(LIBSESSION) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ ntp_launch.c \
		-L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# A host past the net VM's uplink for test_vm_switch: bytes to count.
$(B)/dns_serve: dns_serve.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ dns_serve.c

$(B)/bulk_serve: bulk_serve.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ bulk_serve.c

# A template's own end clears its mark (#open-destroy), as root.
$(B)/test_template_end: test_template_end.c $(RO)/e2e.o $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_template_end.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

# The switch, live, end to end (5b-5d, 3a-3d, stage 4), as root.
$(B)/test_vm_switch: test_vm_switch.c $(RO)/e2e.o $(RO)/tally.o vmsw_re.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_vm_switch.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

$(B)/test_shm_alloc: test_shm_alloc.c $(RO)/tally.o $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_shm_alloc.c $(RO)/tally.o $(COMPAT)

# A VM's frames on its GPU device: guest_kms.c on a fake libdrm, whose
# headers it needs and whose library it does not link.
DRM_CFLAGS != pkg-config --cflags libdrm 2>/dev/null || echo
$(B)/test_gkms: test_gkms.c $(RO)/tally.o ../bin/scrotwmd/guest_kms.c ../bin/scrotwmd/guest_kms.h | $(B)
	$(CC) $(CFLAGS) $(DRM_CFLAGS) $(LDFLAGS) -o $@ test_gkms.c $(RO)/tally.o \
	    ../bin/scrotwmd/guest_kms.c

# The held chain's timer is 1 second here, not 10: the test waits it out.
# The VMM's filter too: a child installs it as the device leaves it.
$(B)/test_vgpu: test_vgpu.c $(RO)/tally.o vgfx_fake.c vgfx_fake.h ../vmm/virtio_gpu.c \
    $(RO)/virtqueue.o ../vmm/vmm.h ../vmm/pci.h ../vmm/virtio_mmio.h \
    ../vmm/virtqueue.h ../vmm/vgpu_wire.h ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c \
    ../lib/libsession/net_switch.h \
    ../vmm/seccomp_vmm.c ../lib/libsession/seccomp.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -DVGPU_HOLD_MS=1000 -o $@ \
		test_vgpu.c $(RO)/tally.o vgfx_fake.c ../vmm/virtio_gpu.c $(RO)/virtqueue.o \
		../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c \
		../lib/libsession/seccomp.c

# vmm-gfx's server on a fake virglrenderer (vgfx_virgl.c, and the header
# of its calls in virgl/), with its own seccomp list and the builder.
VGFX_SRCS = test_vgfx.c tally.c vgfx_virgl.c ../bin/vmm-gfx/gfx.c ../lib/libsession/net_rec.c \
	../bin/vmm-gfx/seccomp_gfx.c ../lib/libsession/seccomp.c
VGFX_DEPS = $(VGFX_SRCS) vgfx_virgl.h virgl/virglrenderer.h \
	../bin/vmm-gfx/gfx.h ../vmm/vgpu_wire.h ../vmm/vgpu_frame.h \
	../vmm/virtio_mmio.h ../lib/libsession/seccomp.h
$(B)/test_vgfx: $(VGFX_DEPS) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -Ivirgl $(LDFLAGS) -pthread -o $@ \
		$(VGFX_SRCS)

$(B)/test_virtqueue: test_virtqueue.c $(RO)/tally.o $(RO)/virtqueue.o ../vmm/vmm.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_virtqueue.c $(RO)/tally.o $(RO)/virtqueue.o

$(B)/test_vcon: test_vcon.c $(RO)/tally.o ../vmm/virtio_console.c ../vmm/vgfx_trunk.c ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c $(RO)/virtqueue.o ../vmm/vmm.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h ../vmm/vgpu_trunk.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ test_vcon.c $(RO)/tally.o ../vmm/virtio_console.c ../vmm/vgfx_trunk.c ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c $(RO)/virtqueue.o

$(B)/test_vblk: test_vblk.c $(RO)/tally.o two_vcpus.h ../vmm/virtio_blk.c $(RO)/virtqueue.o ../vmm/vmm.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ test_vblk.c $(RO)/tally.o ../vmm/virtio_blk.c $(RO)/virtqueue.o

$(B)/test_vballoon: test_vballoon.c $(RO)/tally.o two_vcpus.h ../vmm/virtio_balloon.c $(RO)/virtqueue.o ../vmm/vmm.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ test_vballoon.c $(RO)/tally.o ../vmm/virtio_balloon.c $(RO)/virtqueue.o

$(B)/test_vnet: test_vnet.c $(RO)/tally.o ../vmm/virtio_net.c $(RO)/virtqueue.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c ../lib/libsession/seccomp.c ../vmm/vmm.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h ../lib/libsession/net_switch.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -Wl,--wrap=ioctl -o $@ test_vnet.c $(RO)/tally.o ../vmm/virtio_net.c $(RO)/virtqueue.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c ../lib/libsession/seccomp.c

$(B)/test_vgfx_trunk: test_vgfx_trunk.c $(RO)/tally.o ../vmm/vgfx_trunk.c ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c ../lib/libsession/seccomp.c ../vmm/vmm.h ../vmm/vgpu_trunk.h ../vmm/vgpu_wire.h ../lib/libsession/net_switch.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_vgfx_trunk.c $(RO)/tally.o ../vmm/vgfx_trunk.c ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c ../lib/libsession/seccomp.c

# The GEM leg of the gfx VM's trunk, on fakes (doc/design-gfx-vm.md,
# decisions 37 to 45), its good path under the gfx VM's filter.
$(B)/test_gfxvm_map: test_gfxvm_map.c $(RO)/tally.o ../vmm/vgfx_trunk.c \
    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c \
    ../lib/libsession/seccomp.c ../vmm/vmm.h ../vmm/vgpu_trunk.h \
    ../vmm/vgpu_frame.h ../vmm/vgpu_wire.h ../lib/libsession/net_switch.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_gfxvm_map.c $(RO)/tally.o ../vmm/vgfx_trunk.c \
	    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c \
	    ../lib/libsession/seccomp.c

$(B)/test_gfxvm_agent: test_gfxvm_agent.c $(RO)/tally.o ../lib/libsession/gfxvm_agent.c ../lib/libsession/gfxvm_agent.h ../vmm/vgpu_trunk.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_gfxvm_agent.c $(RO)/tally.o ../lib/libsession/gfxvm_agent.c

# The gfx VM's jail of a vmm-gfx (doc/design-gfx-vm.md, decision 26), run
# as root by check-root on jail_probe, static: the jail's root is empty.
$(B)/test_gfxvm_jail: test_gfxvm_jail.c $(RO)/tally.o ../lib/libsession/gfxvm_jail.c \
    ../lib/libsession/gfxvm_jail.h ../lib/libsession/session_caps.c \
    ../lib/libsession/sysfs.c ../lib/libsession/beneath.c $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_gfxvm_jail.c $(RO)/tally.o \
	    ../lib/libsession/gfxvm_jail.c ../lib/libsession/session_caps.c \
	    ../lib/libsession/sysfs.c ../lib/libsession/beneath.c $(COMPAT)

$(B)/jail_probe: jail_probe.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ jail_probe.c

# The gfx VM's /init for check-gfx-fuzz's gfx VM leg (test_gfxvm_fuzz.sh;
# doc/design-gfx-vm.md), static: alone in an initramfs with the
# fuzzer, its loader and libraries.
$(B)/gfxvm_fuzz: gfxvm_fuzz.c Makefile | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ gfxvm_fuzz.c

$(B)/test_vfs_fuse: test_vfs_fuse.c $(RO)/tally.o ../vmm/fuse_srv.c ../vmm/fuse_srv.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_vfs_fuse.c $(RO)/tally.o ../vmm/fuse_srv.c

$(B)/test_virtio_fs: test_virtio_fs.c $(RO)/tally.o two_vcpus.h ../vmm/virtio_fs.c ../vmm/fuse_srv.c $(RO)/virtqueue.o ../vmm/vmm.h ../vmm/virtio_mmio.h ../vmm/virtqueue.h ../vmm/fuse_srv.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ test_virtio_fs.c $(RO)/tally.o ../vmm/virtio_fs.c ../vmm/fuse_srv.c $(RO)/virtqueue.o

$(B)/test_vmm_halt: test_vmm_halt.c $(RO)/tally.o ../vmm/seccomp_vmm.c ../vmm/kvm.c ../vmm/serial.c ../vmm/arch_x86_64.c ../vmm/pci.c ../vmm/acpi.c ../lib/libdigest/sha256.c ../vmm/virtio_console.c ../vmm/vgfx_trunk.c ../vmm/virtio_blk.c ../vmm/virtio_fs.c ../vmm/virtio_balloon.c ../vmm/virtio_gpu.c ../vmm/virtio_net.c ../vmm/fuse_srv.c $(RO)/virtqueue.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/vmm.h ../vmm/pci.h ../lib/libsession/net_switch.h ../lib/libdigest/sha256.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -Wl,--wrap=pthread_kill -o $@ \
	    test_vmm_halt.c $(RO)/tally.o \
		../vmm/kvm.c ../vmm/serial.c ../vmm/arch_x86_64.c ../vmm/pci.c ../vmm/acpi.c ../lib/libdigest/sha256.c ../vmm/virtio_console.c ../vmm/vgfx_trunk.c ../vmm/virtio_blk.c ../vmm/virtio_fs.c ../vmm/virtio_balloon.c ../vmm/virtio_gpu.c ../vmm/virtio_net.c ../vmm/fuse_srv.c $(RO)/virtqueue.o \
		../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/seccomp_vmm.c \
		../lib/libsession/seccomp.c

# The in-process signify verifier over the real signed index; links the
# vendored crypto in via libsession, so it needs no vmm backend and runs
# wherever the blob is built.  test_kernel.sh drives it.
$(B)/test_signify: test_signify.c $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_signify.c $(RO)/tally.o \
	    -L$(BUILDDIR)/lib/libsession -lsession \
	    -L$(BUILDDIR)/lib/libcompat -lcompat

# What check-kernel needs beyond the libraries; empty where there is no backend.
kvm-tests: $(B)/vm_wire_test $(B)/test_signify $(KVM_TESTS)

$(B)/test_isolation: test_isolation.c $(RO)/tally.o $(LIBBUS) $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_isolation.c $(RO)/tally.o -L$(BUILDDIR)/lib/libbus -lbus -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

SEAT_CFLAGS != pkg-config --cflags libseat 2>/dev/null || echo
SEAT_LIBS != pkg-config --libs libseat 2>/dev/null || echo -lseat

$(B)/test_seat_live: test_seat_live.c $(RO)/tally.o | $(B)
	$(CC) $(CFLAGS) $(SEAT_CFLAGS) $(LDFLAGS) -o $@ test_seat_live.c $(RO)/tally.o $(SEAT_LIBS)

$(B)/test_resolv: test_resolv.c $(RO)/tally.o ../kernel/resolv.c ../kernel/resolv.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_resolv.c $(RO)/tally.o ../kernel/resolv.c

$(B)/test_fb_cmdline: test_fb_cmdline.c $(RO)/tally.o ../kernel/fb_cmdline.c ../kernel/fb_cmdline.h ../lib/libbus/bus_msg.h ../lib/libsession/session_uid.c ../lib/libsession/session_uid.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_fb_cmdline.c $(RO)/tally.o ../kernel/fb_cmdline.c ../lib/libsession/session_uid.c

$(B)/test_count: test_count.c $(RO)/tally.o ../kernel/count.c ../kernel/count.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_count.c $(RO)/tally.o ../kernel/count.c

$(B)/test_media_key: test_media_key.c $(RO)/tally.o ../scripts/appliance/media-init | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ test_media_key.c $(RO)/tally.o

$(B)/test_modules: test_modules.c $(RO)/tally.o ../kernel/modules.c ../kernel/modules.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_modules.c $(RO)/tally.o ../kernel/modules.c

$(B)/test_osrelease: test_osrelease.c $(RO)/tally.o ../kernel/osrelease.c ../kernel/osrelease.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_osrelease.c $(RO)/tally.o ../kernel/osrelease.c

# The sources many tests link, compiled once (their objects, not each
# test's own copy): the C tally, the e2e library, the virtqueue.
$(RO):
	mkdir -p $@
$(RO)/tally.o: tally.c Makefile | $(RO)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
$(RO)/e2e.o: e2e.c Makefile | $(RO)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
# The device models under clang's ThreadSanitizer: two vcpus at a
# register block at once (test_two_vcpus) is a
# race reported if a device's mutex is missing, which a plain build of the
# same test cannot see.  clang, since gcc has no libtsan here.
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
    ../vmm/seccomp_vmm.c ../lib/libsession/seccomp.c tally.c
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
	$(TSAN_CC) $(TSAN_FLAGS) -D_GNU_SOURCE -DSWM_GFX_CENSUS -Ivirgl -o $@ \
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

$(RO)/virtqueue.o: ../vmm/virtqueue.c Makefile | $(RO)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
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

$(B)/test_vmm_brk: $(BRK_SRCS) $(VMM_BRK) ../vmm/brk_malloc.h ../vmm/fuse_srv.h ../vmm/vmm.h ../lib/libsession/seccomp.h ../lib/libsession/net_switch.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(BRK_SRCS) $(VMM_BRK)

# The keyboard F2's and F11's asked acts take (bin/swm-wl/wl_gate.h).
$(B)/test_panel_gate: test_panel_gate.c ../bin/swm-wl/wl_gate.h $(RO)/tally.o | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_panel_gate.c $(RO)/tally.o

# F11's screen in every state (doc/design-timemachine.md, "The screen").
$(B)/test_f11_screen: test_f11_screen.c ../bin/swm-wl/wl_f11.c ../bin/swm-wl/wl_f11.h $(RO)/tally.o $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -I.. $(LDFLAGS) -o $@ test_f11_screen.c ../bin/swm-wl/wl_f11.c \
		$(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

$(B)/test_vmm_serial: test_vmm_serial.c ../vmm/serial.c ../vmm/vmm.h $(RO)/tally.o | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_vmm_serial.c ../vmm/serial.c $(RO)/tally.o

$(B)/test_acpi: test_acpi.c $(RO)/tally.o ../vmm/acpi.c ../vmm/acpi.h ../vmm/vmm.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_acpi.c $(RO)/tally.o ../vmm/acpi.c

# pci.c on fake functions and a fake KVM (test_pci.c's ioctl), with the
# VMM's filter for its route rule.
$(B)/test_pci: $(PCI_SRCS) ../vmm/pci.h ../vmm/vmm.h \
    ../lib/libsession/seccomp.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(PCI_SRCS)

# The entropy device on virtio-pci, on the bus, a fake KVM and a fake
# getrandom (test_vrng.c's), the test playing the guest's driver.
VRNG_SRCS = test_vrng.c ../vmm/virtio_rng.c ../vmm/virtio_pci.c ../vmm/pci.c tally.c
$(B)/test_vrng: $(VRNG_SRCS) $(RO)/virtqueue.o ../vmm/virtio_pci.h \
    ../vmm/pci.h ../vmm/vmm.h ../vmm/virtqueue.h ../vmm/virtio_mmio.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(VRNG_SRCS) $(RO)/virtqueue.o

# A whole GPU's setup and its function on the bus (vfio.c, pci.c) on a fake
# VFIO and a fake KVM (test_vfio.c's ioctl, pwritev, preadv, ppoll and
# clock_nanosleep), with kvm.c's run for the signals' exit codes and
# EFAULT's, and the VMM's filter for its rules with -V.
$(B)/test_vfio: $(VFIO_SRCS) ../vmm/vmm.h ../vmm/vmm_exit.h ../vmm/pci.h \
    ../lib/libsession/seccomp.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(VFIO_SRCS)

$(B)/test_vmm_load: test_vmm_load.c $(RO)/tally.o ../vmm/kvm.c ../vmm/serial.c ../vmm/arch_x86_64.c ../vmm/pci.c ../vmm/acpi.c ../lib/libdigest/sha256.c ../vmm/virtio_console.c ../vmm/vgfx_trunk.c ../vmm/virtio_blk.c ../vmm/virtio_fs.c ../vmm/virtio_balloon.c ../vmm/virtio_gpu.c ../vmm/virtio_net.c ../vmm/fuse_srv.c $(RO)/virtqueue.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/vmm.h ../vmm/pci.h ../lib/libsession/net_switch.h ../vmm/bzimage.h ../vmm/acpi.h ../lib/libdigest/sha256.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ test_vmm_load.c $(RO)/tally.o \
		../vmm/kvm.c ../vmm/serial.c ../vmm/arch_x86_64.c ../vmm/pci.c ../vmm/acpi.c ../lib/libdigest/sha256.c ../vmm/virtio_console.c ../vmm/vgfx_trunk.c ../vmm/virtio_blk.c ../vmm/virtio_fs.c ../vmm/virtio_balloon.c ../vmm/virtio_gpu.c ../vmm/virtio_net.c ../vmm/fuse_srv.c $(RO)/virtqueue.o \
		../lib/libsession/net_switch.c ../lib/libsession/net_rec.c

$(B)/test_sha256: test_sha256.c $(RO)/tally.o ../lib/libdigest/sha256.c ../lib/libdigest/sha256.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_sha256.c $(RO)/tally.o ../lib/libdigest/sha256.c

$(B)/test_seccomp: test_seccomp.c $(RO)/tally.o ../lib/libsession/seccomp.c ../lib/libsession/seccomp.h ../lib/libsession/seccomp_app.c ../lib/libsession/seccomp_app.h ../lib/libsession/seccomp_dom0.c ../lib/libsession/seccomp_dom0.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_seccomp.c $(RO)/tally.o ../lib/libsession/seccomp.c ../lib/libsession/seccomp_app.c ../lib/libsession/seccomp_dom0.c

$(B)/test_vmm_fb: test_vmm_fb.c $(RO)/tally.o $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_vmm_fb.c $(RO)/tally.o -L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

$(B)/test_seat: test_seat.c $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_seat.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

$(B)/test_ns_security: test_ns_security.c $(RO)/tally.o root_store.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_ns_security.c $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

$(B)/ns_verifier: ns_verifier.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ ns_verifier.c

# Network truth probe — static so it runs on any distro root.
$(B)/netprobe: netprobe.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ netprobe.c

# Seccomp truth probe — static, same reason.
$(B)/secprobe: secprobe.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ secprobe.c

# A daemon that ignores TERM: the KILL escalation's only real target.
# Static: test_session's vm_pdeathsig runs it as a VMM, in a VMM's empty
# root, where there is no loader (and remade when this rule changes: a
# dynamic copy fails there only at exec).
$(B)/ignore_term: ignore_term.c Makefile | $(B)
	$(CC) $(CFLAGS) -fPIE $(LDFLAGS) -static-pie -o $@ ignore_term.c

# A VMM's jail seen from inside (test_session's vm_jail): run as a VMM, in
# a VMM's empty root, so static too.
$(B)/vmjail_probe: vmjail_probe.c Makefile | $(B)
	$(CC) $(CFLAGS) -fPIE $(LDFLAGS) -static-pie -o $@ vmjail_probe.c

# A vmm-gfx's jail seen from inside (test_session's gfx_jail), the same.
$(B)/gfxjail_probe: gfxjail_probe.c Makefile | $(B)
	$(CC) $(CFLAGS) -fPIE $(LDFLAGS) -static-pie -o $@ gfxjail_probe.c

# A daemon that handshakes then writes junk: drives the compositor's
# recv-error funnel, the path a clean crash (HANGUP) never takes.
$(B)/garbage_session: garbage_session.c $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ garbage_session.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

# A session of a bus minor of its own that sends frame buffers dom0
# must refuse (test_dom0_globals.sh).
$(B)/buf_session: buf_session.c $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ buf_session.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

# A session whose pid dies while a child keeps the bus open: SIGCHLD
# with no hangup — the only deterministic driver of the sweep's
# reaped-pid stamp.
$(B)/linger_session: linger_session.c $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ linger_session.c \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

$(B)/test_launch_app: test_launch_app.c root_store.h $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_launch_app.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

$(B)/test_session_ns: test_session_ns.c root_store.h $(LIBSESSION) $(LIBBUS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_session_ns.c \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)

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
$(B)/fuzz_bus_msg: fuzz_bus_msg.c ../lib/libbus/bus_msg.c \
    ../lib/libbus/bus_msg.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -I.. -o $@ fuzz_bus_msg.c \
		../lib/libbus/bus_msg.c

# The GPU device the same way (doc/design-vm-gpu.md):
# virtio_gpu.c and virtqueue.c built in from source, on guest RAM and a
# pixel window between guard pages, the 3D paths' peer the fake vmm-gfx;
# its corpus one good chain of each command.  An input may hold the
# largest command the device takes (-max_len).
$(B)/fuzz_vgpu: fuzz_vgpu.c vgfx_fake.c vgfx_fake.h ../vmm/virtio_gpu.c \
    ../vmm/virtqueue.c ../vmm/vmm.h ../vmm/pci.h ../vmm/virtio_mmio.h \
    ../vmm/virtqueue.h ../vmm/vgpu_wire.h ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c \
    ../lib/libsession/net_switch.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -pthread -I.. -o $@ \
		fuzz_vgpu.c vgfx_fake.c ../vmm/virtio_gpu.c ../vmm/virtqueue.c \
		../lib/libsession/net_switch.c ../lib/libsession/net_rec.c

# The same device from its other side: vmm-gfx's bytes on the -R socket,
# at setup and with chains held, to the VMM's reader.  Its corpus
# one good answer of each kind and one of each refusal.
$(B)/fuzz_vgfx: fuzz_vgfx.c vgfx_fake.c vgfx_fake.h ../vmm/virtio_gpu.c \
    ../vmm/virtqueue.c ../vmm/vmm.h ../vmm/pci.h ../vmm/virtio_mmio.h \
    ../vmm/virtqueue.h ../vmm/vgpu_wire.h ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c \
    ../lib/libsession/net_switch.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -pthread -I.. -o $@ \
		fuzz_vgfx.c vgfx_fake.c ../vmm/virtio_gpu.c ../vmm/virtqueue.c \
		../lib/libsession/net_switch.c ../lib/libsession/net_rec.c

# vmm-gfx's reader (doc/design-vmm-gfx.md): the VMM's bytes to
# bin/vmm-gfx/gfx.c on the fake virglrenderer of test_vgfx.  Its corpus
# one good run of each message and the refusals the fake gives.
$(B)/fuzz_vgfx_wire: fuzz_vgfx_wire.c vgfx_virgl.c vgfx_virgl.h \
    virgl/virglrenderer.h ../bin/vmm-gfx/gfx.c ../lib/libsession/net_rec.c \
    ../bin/vmm-gfx/gfx.h \
    ../vmm/vgpu_wire.h ../vmm/vgpu_frame.h ../vmm/virtio_mmio.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -pthread -D_GNU_SOURCE -I.. \
		-Ivirgl -o $@ fuzz_vgfx_wire.c vgfx_virgl.c ../bin/vmm-gfx/gfx.c \
		../lib/libsession/net_rec.c

# vmm-gfx's frame channel (doc/design-vm-frames.md): vgf_check and
# the compositor's bytes to the export, between the VMM's creates and
# unrefs, on the same fakes.  Its corpus one good EXPORT of each answer,
# on both paths, and one message of each kind the channel closes on.
$(B)/fuzz_vgfx_frame: fuzz_vgfx_frame.c vgfx_virgl.c vgfx_virgl.h \
    virgl/virglrenderer.h ../bin/vmm-gfx/gfx.c ../lib/libsession/net_rec.c \
    ../bin/vmm-gfx/gfx.h \
    ../vmm/vgpu_wire.h ../vmm/vgpu_frame.h ../vmm/virtio_mmio.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -pthread -D_GNU_SOURCE -I.. \
		-Ivirgl -o $@ fuzz_vgfx_frame.c vgfx_virgl.c ../bin/vmm-gfx/gfx.c \
		../lib/libsession/net_rec.c

# The screen's import channel (doc/design-gfx-all-vm.md): swm-wl's
# IMPORT and DROP and raw bytes with descriptors, between the guest's
# blobs of the import half, on the same fakes.  Its corpus one good
# IMPORT, blob, EXPORT and DROP, and one message of each kind the
# channel closes on.
$(B)/fuzz_vgfx_import: fuzz_vgfx_import.c vgfx_virgl.c vgfx_virgl.h \
    virgl/virglrenderer.h ../bin/vmm-gfx/gfx.c ../lib/libsession/net_rec.c \
    ../bin/vmm-gfx/gfx.h \
    ../vmm/vgpu_wire.h ../vmm/vgpu_frame.h ../vmm/virtio_mmio.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -pthread -D_GNU_SOURCE -I.. \
		-Ivirgl -o $@ fuzz_vgfx_import.c vgfx_virgl.c \
		../bin/vmm-gfx/gfx.c ../lib/libsession/net_rec.c

# The PCI bus's config space and BARs (doc/design-vm-pci.md):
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
# function passed through (doc/design-vm-vfio.md), vfio.c
# built in from source on the harness's fake VFIO, takes the same
# records, its MSI and MSI-X with them.
$(B)/fuzz_pci: fuzz_pci.c ../vmm/pci.c ../vmm/virtio_pci.c ../vmm/virtqueue.c \
    ../vmm/vfio.c ../vmm/pci.h ../vmm/vmm.h ../vmm/acpi.h \
    ../vmm/virtio_pci.h ../vmm/virtqueue.h ../vmm/virtio_mmio.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -Wall -Wextra -Werror \
		-pthread -I.. -o $@ fuzz_pci.c ../vmm/pci.c \
		../vmm/virtio_pci.c ../vmm/virtqueue.c ../vmm/vfio.c

# The gfx VM's trunk on the VMM's side (doc/design-gfx-vm.md): the
# gfx VM's stream down, or clients' messages up, to four real ports;
# or the GEM leg's stream and the slots' frame channels' replies.
$(B)/fuzz_vgfx_trunk: fuzz_vgfx_trunk.c ../vmm/vgfx_trunk.c \
    ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/vgpu_trunk.h ../vmm/vgpu_wire.h \
    ../vmm/vgpu_frame.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -Wall -Wextra -Werror -I.. \
		-o $@ fuzz_vgfx_trunk.c ../vmm/vgfx_trunk.c \
		../lib/libsession/net_switch.c ../lib/libsession/net_rec.c

# The gfx VM's reader of its trunk (doc/design-gfx-vm.md): the
# trunk as read, in chunks.
$(B)/fuzz_gfxvm_agent: fuzz_gfxvm_agent.c ../lib/libsession/gfxvm_agent.c \
    ../lib/libsession/gfxvm_agent.h ../vmm/vgpu_trunk.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -Wall -Wextra -Werror -I.. \
		-o $@ fuzz_gfxvm_agent.c ../lib/libsession/gfxvm_agent.c

# GPU hang blame's parser and join (doc/design-gpu-blame.md): records
# split at NUL bytes, each parsed and joined; its corpus the fixture
# records of mon_hang/.
$(B)/fuzz_mon_hang: fuzz_mon_hang.c ../lib/libsession/mon_hang.c \
    ../lib/libsession/mon_hang.h | $(B)
	clang -g -O1 -fsanitize=fuzzer,address,undefined \
		-fno-sanitize-recover=undefined -Wall -Wextra -Werror -I.. \
		-o $@ fuzz_mon_hang.c ../lib/libsession/mon_hang.c

# vkr's decoder, Venus's in virglrenderer (doc/design-vmm-gfx.md):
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
FUZZ_FLAGS = -g -O1 -fsanitize=fuzzer,address,undefined \
	-fno-sanitize-recover=undefined -pthread
$(VKR_STAMP): ../mk/agent.mk ../bin/swm-wl/upstream \
    ../bin/swm-wl/virglrenderer.patch ../bin/swm-wl/virglrenderer.audit \
    ../doc/design-vmm-gfx.md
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
$(B)/vkr_%.o: $(VKR_STAMP) vkr/config.h vkr/virgl-version.h | $(B)
	clang $(subst =fuzzer,=fuzzer-no-link,$(FUZZ_FLAGS)) -std=gnu11 -w \
		-D_GNU_SOURCE -DNDEBUG $(VKR_INC) -c -o $@ \
		$(VKR_SRC)/venus/vkr_$*.c
$(B)/fuzz_vkr_cs: fuzz_vkr_cs.c $(B)/fuzz_vkr_cs_stubs.h $(B)/vkr_cs.o \
    $(B)/vkr_transport.o | $(B)
	clang $(FUZZ_FLAGS) -std=gnu11 -Wall -Wextra -Werror -D_GNU_SOURCE \
		-DNDEBUG -I$(B) $(VKR_INC) -o $@ fuzz_vkr_cs.c \
		$(B)/vkr_cs.o $(B)/vkr_transport.o

# virglrenderer's i915 backend, i915_ccmd.c from the same patched host
# source, on a fake drmIoctl and stubs of the drm context's calls
# (test_vgfx_i915.c): what the guest's execbuffer gives i915.
I915_INC = -Ivkr -isystem $(VKR_SRC) -isystem $(VKR_SRC)/drm \
	-isystem $(VKR_SRC)/drm/drm-uapi -isystem $(VKR_SRC)/drm/i915 \
	-isystem $(VKR_SRC)/mesa -isystem $(VKR_SRC)/mesa/compat \
	-isystem $(VKR_SRC)/mesa/util -isystem $(VKR_SRC)/mesa/pipe \
	-isystem $(VKR_SRC)/gallium/include \
	$(patsubst -I%,-isystem %,$(shell pkg-config --cflags libdrm))
$(B)/i915_ccmd.o: $(VKR_STAMP) vkr/config.h vkr/virgl-version.h | $(B)
	$(CC) -std=gnu11 -w -D_GNU_SOURCE -DENABLE_DRM -DENABLE_DRM_I915 \
		$(I915_INC) -c -o $@ $(VKR_SRC)/drm/i915/i915_ccmd.c
$(B)/test_vgfx_i915: test_vgfx_i915.c $(RO)/tally.o $(B)/i915_ccmd.o | $(B)
	$(CC) $(CFLAGS) -std=gnu11 -D_GNU_SOURCE -DENABLE_DRM \
		-DENABLE_DRM_I915 $(I915_INC) $(LDFLAGS) -o $@ \
		test_vgfx_i915.c $(RO)/tally.o $(B)/i915_ccmd.o

# vkr's bound of VkInstances and VkDevices: vkr_instance.c, vkr_device.c
# and vkr_physical_device.c from the same patched host source, on a fake
# driver and stubs of the rest of vkr (test_vgfx_vkr.c).
VKRC_OBJS = $(B)/vkrc_instance.o $(B)/vkrc_device.o \
	$(B)/vkrc_physical_device.o
$(B)/vkrc_%.o: $(VKR_STAMP) vkr/config.h vkr/virgl-version.h | $(B)
	$(CC) -std=gnu11 -w -D_GNU_SOURCE $(VKR_INC) -c -o $@ \
		$(VKR_SRC)/venus/vkr_$*.c
$(B)/test_vgfx_vkr: test_vgfx_vkr.c $(RO)/tally.o $(VKRC_OBJS) | $(B)
	$(CC) $(CFLAGS) -std=gnu11 -D_GNU_SOURCE $(VKR_INC) $(LDFLAGS) \
		-o $@ test_vgfx_vkr.c $(RO)/tally.o $(VKRC_OBJS) -pthread
# The same, as the gfx VM's virglrenderer compiles them (SWM_GFXVM).
VKRG_OBJS = $(VKRC_OBJS:$(B)/vkrc_%=$(B)/vkrg_%)
$(B)/vkrg_%.o: $(VKR_STAMP) vkr/config.h vkr/virgl-version.h | $(B)
	$(CC) -std=gnu11 -w -D_GNU_SOURCE -DSWM_GFXVM $(VKR_INC) -c -o $@ \
		$(VKR_SRC)/venus/vkr_$*.c
$(B)/test_vgfx_vkr_gfxvm: test_vgfx_vkr.c $(RO)/tally.o $(VKRG_OBJS) | $(B)
	$(CC) $(CFLAGS) -std=gnu11 -D_GNU_SOURCE -DSWM_GFXVM $(VKR_INC) \
		$(LDFLAGS) -o $@ test_vgfx_vkr.c $(RO)/tally.o $(VKRG_OBJS) -pthread

# anv's count of its i915 objects: intel_gem_count.c and its header, new
# files of mesa.patch, taken from it alone into $(B)/mesa-count (patch
# makes them from nothing; no tarball, nothing fetched) and compiled
# alone (test_vgfx_anv.c).
MESA_COUNT = $(B)/mesa-count/src/intel/common
$(MESA_COUNT)/intel_gem_count.c: ../bin/swm-wl/mesa.patch | $(B)
	rm -rf $(B)/mesa-count && mkdir -p $(B)/mesa-count
	awk '/^diff -ru /{ p = ($$0 ~ /intel_gem_count\.[ch] /) } p' \
	    ../bin/swm-wl/mesa.patch | patch -p1 -s -d $(B)/mesa-count
	test -f $(MESA_COUNT)/intel_gem_count.h && test -f $@
$(B)/test_vgfx_anv: test_vgfx_anv.c $(RO)/tally.o $(MESA_COUNT)/intel_gem_count.c | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -isystem $(MESA_COUNT) $(LDFLAGS) \
		-o $@ test_vgfx_anv.c $(RO)/tally.o $(MESA_COUNT)/intel_gem_count.c

fuzz: $(B)/fuzz_bus_msg $(B)/fuzz_vgpu $(B)/fuzz_vgfx $(B)/fuzz_vgfx_wire \
    $(B)/fuzz_vgfx_frame $(B)/fuzz_vgfx_import $(B)/fuzz_vkr_cs $(B)/fuzz_pci $(B)/fuzz_mon_hang $(B)/fuzz_vgfx_trunk $(B)/fuzz_gfxvm_agent
	mkdir -p $(B)/fuzz_bus_msg.corpus $(B)/fuzz_vgpu.corpus \
		$(B)/fuzz_vgfx.corpus $(B)/fuzz_vgfx_wire.corpus \
		$(B)/fuzz_vgfx_frame.corpus $(B)/fuzz_vgfx_import.corpus \
		$(B)/fuzz_vkr_cs.corpus \
		$(B)/fuzz_pci.corpus $(B)/fuzz_mon_hang.corpus \
		$(B)/fuzz_vgfx_trunk.corpus $(B)/fuzz_gfxvm_agent.corpus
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

# Each harness run under -close_fd_mask=2 writes BUG's reason to a copy
# of stderr made before the mask.  SWM_FUZZ_BUG makes the harness BUG on
# its first input with the variable's value: the run must fail and the
# reason must be in its log.
fuzz-check: $(B)/fuzz_bus_msg $(B)/fuzz_vgpu $(B)/fuzz_vgfx \
    $(B)/fuzz_vgfx_wire $(B)/fuzz_vgfx_frame $(B)/fuzz_vgfx_import \
    $(B)/fuzz_vkr_cs $(B)/fuzz_pci $(B)/fuzz_mon_hang $(B)/fuzz_vgfx_trunk \
    $(B)/fuzz_gfxvm_agent
	rm -rf $(B)/fuzz_check
	mkdir -p $(B)/fuzz_check/bus $(B)/fuzz_check/vgpu \
		$(B)/fuzz_check/vgfx $(B)/fuzz_check/vgfx_wire \
		$(B)/fuzz_check/vgfx_frame $(B)/fuzz_check/vgfx_import \
		$(B)/fuzz_check/vkr_cs \
		$(B)/fuzz_check/pci $(B)/fuzz_check/mon_hang \
		$(B)/fuzz_check/vgfx_trunk $(B)/fuzz_check/gfxvm_agent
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
	@mkdir -p $(B)/fuzz_check/bug
	@for f in fuzz_vgfx_wire fuzz_vgfx_frame fuzz_vgfx_import fuzz_vkr_cs \
	    fuzz_pci; do \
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

$(B)/bench_vnet: bench_vnet.c ../vmm/virtio_net.c $(RO)/virtqueue.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c ../vmm/vmm.h ../lib/libsession/net_switch.h | $(B)
	$(CC) $(CFLAGS) -O2 $(LDFLAGS) -pthread -o $@ bench_vnet.c \
		../vmm/virtio_net.c $(RO)/virtqueue.o ../lib/libsession/net_switch.c ../lib/libsession/net_rec.c

cover: | $(B)
	rm -rf $(COVER) && mkdir -p $(COVER)
	$(CC) $(CFLAGS) -O0 --coverage -o $(COVER)/switch test_net_switch.c tally.c \
		../lib/libsession/net_switch.c ../lib/libsession/net_rec.c
	$(COVER)/switch
	gcov -n -b -c $(COVER)/switch-net_switch.gcda \
		$(COVER)/switch-net_rec.gcda > $(COVER)/switch.txt 2>&1
	@$(call COVER_GATE,net_switch.c,$(COVER)/switch.txt)
	@$(call COVER_GATE,net_rec.c,$(COVER)/switch.txt)
	$(CC) $(CFLAGS) -O0 --coverage -o $(COVER)/bus test_bus_msg.c tally.c \
		../lib/libbus/bus_msg.c
	$(COVER)/bus
	gcov -n -b -c $(COVER)/bus-bus_msg.gcda > $(COVER)/bus.txt 2>&1
	@$(call COVER_GATE,bus_msg.c,$(COVER)/bus.txt)
	$(CC) $(CFLAGS) -I.. -O0 --coverage -o $(COVER)/safe test_safe_text.c tally.c \
		../lib/libswm/safe_text.c
	$(COVER)/safe
	gcov -n -b -c $(COVER)/safe-safe_text.gcda > $(COVER)/safe.txt 2>&1
	@$(call COVER_GATE,safe_text.c,$(COVER)/safe.txt)
	$(CC) $(CFLAGS) -I.. -O0 --coverage -o $(COVER)/alert test_alert.c tally.c \
		../lib/libsession/alert.c
	$(COVER)/alert ../doc/installing.md
	gcov -n -b -c $(COVER)/alert-alert.gcda > $(COVER)/alert.txt 2>&1
	@$(call COVER_GATE,alert.c,$(COVER)/alert.txt)
	$(CC) $(CFLAGS) -O0 --coverage -o $(COVER)/guru test_guru_set.c tally.c \
		../bin/swm-wl/guru_set.c ../lib/libsession/alert.c $(COMPAT)
	$(COVER)/guru
	gcov -n -b -c $(COVER)/guru-guru_set.gcda > $(COVER)/guru.txt 2>&1
	@$(call COVER_GATE,guru_set.c,$(COVER)/guru.txt)
	$(CC) $(CFLAGS) -I.. -O0 --coverage -o $(COVER)/chan test_mon_sync.c tally.c \
		../lib/libsession/mon_sync.c ../lib/libsession/net_relay.c \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
	$(COVER)/chan
	gcov -n -b -c $(COVER)/chan-mon_sync.gcda \
		$(COVER)/chan-net_relay.gcda > $(COVER)/chan.txt 2>&1
	@$(call COVER_GATE,mon_sync.c,$(COVER)/chan.txt)
	@$(call COVER_GATE,net_relay.c,$(COVER)/chan.txt)
	$(CC) $(CFLAGS) -I.. -O0 --coverage -o $(COVER)/async test_mon_async.c tally.c \
		../lib/libsession/mon_async.c \
		-L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)
	$(COVER)/async
	gcov -n -b -c $(COVER)/async-mon_async.gcda > $(COVER)/async.txt 2>&1
	@$(call COVER_GATE,mon_async.c,$(COVER)/async.txt)
	$(CC) $(CFLAGS) -I.. -O0 --coverage -o $(COVER)/gfx test_mon_gfx.c tally.c \
		../lib/libsession/mon_gfx.c \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)
	$(COVER)/gfx
	gcov -n -b -c $(COVER)/gfx-mon_gfx.gcda > $(COVER)/gfx.txt 2>&1
	@$(call COVER_GATE,mon_gfx.c,$(COVER)/gfx.txt)
	$(CC) $(CFLAGS) -I.. -O0 --coverage -o $(COVER)/trunk test_net_trunk.c tally.c \
		../lib/libsession/net_trunk.c \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT)
	$(COVER)/trunk
	gcov -n -b -c $(COVER)/trunk-net_trunk.gcda > $(COVER)/trunk.txt 2>&1
	@$(call COVER_GATE,net_trunk.c,$(COVER)/trunk.txt)
	$(CC) $(CFLAGS) -I.. -O0 --coverage $(TIME_WRAP) -o $(COVER)/time \
		test_net_time.c tally.c ../lib/libsession/net_time.c ../lib/libsession/beneath.c
	$(COVER)/time
	gcov -n -b -c $(COVER)/time-net_time.gcda > $(COVER)/time.txt 2>&1
	@$(call COVER_GATE,net_time.c,$(COVER)/time.txt)
	$(CC) $(CFLAGS) -I.. -O0 --coverage -o $(COVER)/ntpdns test_net_dns.c tally.c \
		../lib/libsession/net_ntp.c -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)
	$(COVER)/ntpdns
	gcov -n -b -c $(COVER)/ntpdns-net_ntp.gcda > $(COVER)/ntpdns.txt 2>&1
	@$(call COVER_GATE,net_ntp.c,$(COVER)/ntpdns.txt)
	# swm-ntp's own C (make swm-ntp first): -DCOVER records pledge's
	# filter rather than install it, as a child the filter kills writes
	# no coverage; the kill rows are the plain build's.
	$(CC) $(CFLAGS) -DCOVER -Wno-unused-function $(NTP_CFLAGS) -O0 --coverage \
		$(NTP_WRAP) -Wl,--wrap=seccomp_install_rules -o $(COVER)/ntp \
		test_swm_ntp.c tally.c ../bin/swm-ntp/swm_ntp.c ../bin/swm-ntp/compat.c \
		../bin/swm-ntp/pledge.c $(NTP_OBJ)/v_config.o $(NTP_OBJ)/v_log.o \
		$(NTP_OBJ)/v_imsg.o $(NTP_OBJ)/v_imsg-buffer.o \
		-L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)
	$(COVER)/ntp
	gcov -n -b -c $(COVER)/ntp-swm_ntp.gcda $(COVER)/ntp-compat.gcda \
		$(COVER)/ntp-pledge.gcda > $(COVER)/ntp.txt 2>&1
	@$(call COVER_GATE,swm_ntp.c,$(COVER)/ntp.txt)
	@$(call COVER_GATE,compat.c,$(COVER)/ntp.txt)
	@$(call COVER_GATE,pledge.c,$(COVER)/ntp.txt)

# The guest's half of test_vm_gpu.sh, its /init: static, alone in its
# initramfs.
$(B)/vgpu_client: vgpu_client.c vn_cs.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ vgpu_client.c

# The gfx VM's trunk under KVM (test_vm_trunk.sh; doc/design-gfx-vm.md,
# decision 19): trunk_echo the test gfx VM's static /init, trunk_bench
# its monitor and its clients.
$(B)/trunk_echo: trunk_echo.c trunk_answer.h ../vmm/vgpu_trunk.h ../vmm/vgpu_wire.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ trunk_echo.c

$(B)/trunk_bench: trunk_bench.c trunk_answer.h ../vmm/vgfx_trunk.c ../vmm/vgpu_trunk.h $(LIBSESSION) $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ trunk_bench.c ../vmm/vgfx_trunk.c \
		-L$(BUILDDIR)/lib/libsession -lsession $(LIBKEYS) $(COMPAT)

# The guest's client in test_vm_gpu.sh's legs 11 and 12, at /bin/sh in
# their initramfs: static, as the guest has no library to load.
$(B)/vm_color_client: vm_color_client.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ vm_color_client.c

# The window's copy against RAM's, as /init in test_vm_gpu.sh (a VM with
# no GPU device maps the window through /dev/mem as fb_open does).
$(B)/win_copy: win_copy.c ../kernel/fb_cmdline.c ../kernel/fb_cmdline.h | $(B)
	$(CC) $(CFLAGS) -I.. $(LDFLAGS) -static -o $@ win_copy.c \
		../kernel/fb_cmdline.c

# The probe of the kernel's rule for a raised GPU context, run on
# hardware (doc/design-dom0-priority.md, Tests): static, so it runs as a
# container's program and on a BYOL root alike.  Built on demand.
$(B)/gpu_prio: gpu_prio.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ gpu_prio.c -lpthread

# The probe in a VM's root (doc/design-vm-guest-gpu.md): dynamic,
# glibc, so it draws with the Mesa the root's loader finds.  Built on
# demand, not by all: it needs the host's EGL and Wayland headers.
$(B)/gl_probe: gl_probe.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ gl_probe.c \
	    $$(pkg-config --cflags --libs wayland-client wayland-egl egl \
	    glesv2) -ldl

# Hang blame's guest program (doc/design-gpu-blame.md): dynamic,
# against the root's glibc, so it draws with the Mesa the root's loader
# finds.  Built on demand, not by all: it needs the host's EGL headers.
$(B)/gpu_hang: gpu_hang.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ gpu_hang.c \
	    $$(pkg-config --cflags --libs egl glesv2)

# The guest's half of test_vm_pci.sh, its /init: static, alone in its
# initramfs.
$(B)/pci_client: pci_client.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ pci_client.c

# M6 of VFIO on an Ada card (step 19): swm-vmm's start with a whole
# GPU, as root on the host (regress/vfio_start.sh).
$(B)/vfio_start: vfio_start.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ vfio_start.c

# M0 of the GPU hand-off on an Ada card (step 22): the probe's steps
# 3 to 11 as root on the host (regress/gpu_rom_probe.sh).
$(B)/gpu_rom_probe: gpu_rom_probe.c ../lib/libdigest/sha256.c \
    ../lib/libdigest/sha256.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ gpu_rom_probe.c ../lib/libdigest/sha256.c

# The stand-in for dom0 in the measure (doc/design-vfio-copyout.md,
# "The measure", decision 11): vm_wire_test's hold mode with vm_d0.c,
# which shows the window on the host's Intel GPU.  Built on demand, not
# by all: it needs the host's EGL, GLES2 and GBM.
$(B)/vm_d0: vm_wire_test.c vm_d0.c vm_d0_strip.c vm_d0.h $(LIBBUS) \
    $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -DVM_D0 $(LDFLAGS) -o $@ vm_wire_test.c vm_d0.c \
		vm_d0_strip.c \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT) \
		$$(pkg-config --cflags --libs egl glesv2 gbm)

# The measure's page and settings for a session on the host
# (regress/vfio_start.sh none, M5), as the guest volume has them.
measure-files:
	install -D -m 0644 vm_d0.html $(B)/vm_d0.files/vm_d0.html
	install -D -m 0644 vm_d0.user.js $(B)/vm_d0.files/ff/user.js
	install -D -m 0644 vm_d0.chromium $(B)/vm_d0.files/chromium

# The measure's guest volume: the test page (vm_d0.html), the browsers'
# settings beside it, vm_color_client and gl_probe in the root ROOT, then its
# volume VOL made again from it (scripts/mkvolume.sh), as root.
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
	sudo -n env MKVOLUME_REBUILD=1 sh ../scripts/mkvolume.sh $(ROOT) \
	    $(VOL) $${VOLSIZE:-8G}

# What the card probes run as root on the host (regress/ada_hold.sh and
# its callers).
ada-probes: $(B)/vfio_start \
    $(B)/pci_client $(B)/gpu_rom_probe $(B)/vm_wire_test $(B)/vm_d0 \
    $(B)/win_copy

# test_vm_panic.sh's /init: static, alone in its initramfs.
$(B)/panic_client: panic_client.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -o $@ panic_client.c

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
$(B)/vgfx_fake: vgfx_fake.c vgfx_fake.h ../vmm/vgpu_wire.h ../vmm/virtio_mmio.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -DVGFX_FAKE_MAIN -o $@ vgfx_fake.c

# The same, static: the gfx VM's test /vmm-gfx (test_vm_gfxvm.sh,
# doc/design-gfx-vm.md, decision 29), alone in an initramfs appended to the
# gfxvm blob.
$(B)/vgfx_fake_static: vgfx_fake.c vgfx_fake.h ../vmm/vgpu_wire.h ../vmm/virtio_mmio.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -static -DVGFX_FAKE_MAIN -o $@ vgfx_fake.c

# Host end of the wire: connects to qemu's chardev, or launches
# swm-vmm as a session through the none driver.
# With the screen's dom0 (-S, screen_d0.c): dom0's own import and frame
# channel ends (wl_import.c, wl_fchan.c), and a buffer of the host's GPU.
$(B)/vm_wire_test: vm_wire_test.c screen_d0.c screen_d0.h \
    ../bin/swm-wl/wl_import.c ../bin/swm-wl/wl_fchan.c $(LIBBUS) \
    $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -DSCREEN_D0 -I.. $$(pkg-config --cflags gbm libdrm) \
		$(LDFLAGS) -o $@ vm_wire_test.c screen_d0.c \
		../bin/swm-wl/wl_import.c ../bin/swm-wl/wl_fchan.c \
		-L$(BUILDDIR)/lib/libsession -lsession \
		-L$(BUILDDIR)/lib/libbus -lbus $(COMPAT) \
		$$(pkg-config --libs gbm libdrm)

# GBM: the test plays a dom0 that gives its buffers (dmabuf_given).
$(B)/test_e2e: test_e2e.c $(RO)/tally.o $(LIBBUS) $(LIBCOMPAT) $(BUILDDIR)/bin/scrotwmd/scrotwmd $(B)/wl_test_client $(B)/egl_release.so | $(B)
	$(CC) $(CFLAGS) $$(pkg-config --cflags gbm) $(LDFLAGS) -o $@ test_e2e.c $(RO)/tally.o \
	    -L$(BUILDDIR)/lib/libbus -lbus $(COMPAT) $$(pkg-config --libs gbm)

# The copy leg preloads it into scrotwmd to count its GL context releases.
$(B)/egl_release.so: egl_release.c | $(B)
	$(CC) $(CFLAGS) -fPIC -shared $(LDFLAGS) -o $@ egl_release.c -ldl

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

LAYER_PROTO_XML = ../bin/swm-wl/wlr-layer-shell-unstable-v1.xml
ACTIVATION_PROTO_XML = $(WP_DIR)/staging/xdg-activation/xdg-activation-v1.xml
DECORATION_PROTO_XML = $(WP_DIR)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml

LOCK_PROTO_XML = $(WP_DIR)/staging/ext-session-lock/ext-session-lock-v1.xml

$(B)/ext-session-lock-v1-client.h: $(LOCK_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/ext-session-lock-v1-protocol.c: $(LOCK_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

$(B)/wl_lock_client: wl_lock_client.c $(B)/ext-session-lock-v1-client.h     $(B)/ext-session-lock-v1-protocol.c | $(B)
	$(CC) $(CFLAGS) -I$(B) -o $@ wl_lock_client.c 		$(B)/ext-session-lock-v1-protocol.c -lwayland-client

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

$(B)/wl_test_client: wl_test_client.c $(B)/xdg-shell-protocol.h $(B)/xdg-shell-protocol.c \
    $(B)/wlr-layer-shell-unstable-v1-client.h $(B)/wlr-layer-shell-unstable-v1-protocol.c \
    $(B)/xdg-activation-v1-client.h $(B)/xdg-activation-v1-protocol.c \
    $(B)/xdg-decoration-unstable-v1-client.h $(B)/xdg-decoration-unstable-v1-protocol.c | $(B)
	$(CC) -Wall -Wextra -Werror $(WL_CFLAGS) -I$(B) -o $@ wl_test_client.c \
		$(B)/xdg-shell-protocol.c $(B)/wlr-layer-shell-unstable-v1-protocol.c \
		$(B)/xdg-activation-v1-protocol.c \
		$(B)/xdg-decoration-unstable-v1-protocol.c $(WL_LIBS)

$(B)/wl_globals: wl_globals.c | $(B)
	$(CC) -Wall -Wextra -Werror $(WL_CFLAGS) -o $@ wl_globals.c $(WL_LIBS)

# X11 twin of wl_test_client, for swm-x11 e2e tests.
$(B)/x11_test_client: x11_test_client.c | $(B)
	$(CC) -Wall -Wextra -Werror -o $@ x11_test_client.c \
		$(shell pkg-config --cflags --libs xcb)

# Scriptable Wayland test instrument: checkerboard rendering with
# corner markers, keystroke echo, size reporting, command-driven
# transients — replaces real apps in WM tests.
$(B)/wl_testapp: wl_testapp.c $(B)/xdg-shell-protocol.h \
    $(B)/xdg-shell-protocol.c $(B)/primary-selection-protocol.h \
    $(B)/primary-selection-protocol.c $(LIBCOMPAT) | $(B)
	$(CC) -Wall -Wextra -Werror $(WL_CFLAGS) \
		$(shell pkg-config --cflags xkbcommon) -I.. -I$(B) \
		-o $@ wl_testapp.c $(B)/xdg-shell-protocol.c \
		$(B)/primary-selection-protocol.c \
		$(WL_LIBS) $(shell pkg-config --libs xkbcommon) $(COMPAT)

# A keyboard a test holds and types on when it says so.
VKBD_PROTO_XML = virtual-keyboard-unstable-v1.xml

$(B)/virtual-keyboard-unstable-v1-client.h: $(VKBD_PROTO_XML) | $(B)
	wayland-scanner client-header $< $@.tmp && mv $@.tmp $@

$(B)/virtual-keyboard-unstable-v1-protocol.c: $(VKBD_PROTO_XML) | $(B)
	wayland-scanner private-code $< $@.tmp && mv $@.tmp $@

$(B)/wl_vkbd: wl_vkbd.c $(B)/virtual-keyboard-unstable-v1-client.h \
    $(B)/virtual-keyboard-unstable-v1-protocol.c | $(B)
	$(CC) $(CFLAGS) $(WL_CFLAGS) $(shell pkg-config --cflags xkbcommon) \
		-I$(B) -o $@ wl_vkbd.c \
		$(B)/virtual-keyboard-unstable-v1-protocol.c \
		$(WL_LIBS) $(shell pkg-config --libs xkbcommon)

# Screenshot region analyzer for compositor rendering tests.
$(B)/ppm_region: ppm_region.c | $(B)
	$(CC) $(CFLAGS) -o $@ ppm_region.c

# The guru's band, drawn by the real swm-wl, read back by ppm_region.
$(B)/test_guru_band: test_guru_band.c $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_guru_band.c $(COMPAT)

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
# The build's files, and the tracked tree with its changes: stamps
# rewritten only when they change.
BUILD_TREE = $(OK)/.build-tree
SRC_TREE = $(OK)/.src-tree
TREE_FILES = find $(BUILDDIR) -type f ! -path '$(OK)/*' ! -path '$(B)/cover/*' \
	! -path '$(B)/fuzz_check/*' -printf '%P %T@\n' | sort
SRC_FILES = { git -C .. ls-files -s; git -C .. diff --no-ext-diff HEAD; }
$(BUILD_TREE): suite-trees | $(OK)
	@$(TREE_FILES) | sha256sum | cmp -s - $@ 2>/dev/null || \
	    { $(TREE_FILES) | sha256sum > $@; }
$(SRC_TREE): suite-trees | $(OK)
	@$(SRC_FILES) | sha256sum | cmp -s - $@ 2>/dev/null || \
	    { $(SRC_FILES) | sha256sum > $@; }
suite-trees:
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
	test_conf_man \
	test_libswm \
	test_safe_text \
	test_alert \
	test_mon_hang \
	test_mon_scrub \
	test_gpu_rom \
	test_frame_copy \
	test_vm_d0 \
	test_gpu_cfg \
	test_fbuf \
	test_vm_frames \
	test_frame_give \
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
	test_install_guard \
	test_release_sign \
	test_world_repo \
	test_media_key \
	test_plan_gen \
	test_release_stamp \
	test_dep_names \
	test_keys \
	test_keys_place \
	test_firmware \
	test_home_keys \
	test_ping_range \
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
	test_net_uplink \
	test_net_switch \
	test_net_trunk \
	test_mon_sync \
	test_mon_async \
	test_mon_gfx \
	test_mon_gfxvm \
	test_mon_screen \
	test_mon_log \
	test_mon_points \
	test_panel_gate \
	test_f11_screen \
	test_mon_tm \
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
	test_vgfx_anv \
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
	test_mkguestrd \
	test_mkrootfs
OKS = $(addprefix $(OK)/,$(SUITES)) $(X86_OKS) $(OK)/cover $(OK)/fuzz-check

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

$(OK)/test_alert: $(B)/test_alert ../doc/installing.md | $(OK)
	@echo "=== Running the dom0 alert codes tests ==="
	@$(B)/test_alert ../doc/installing.md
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

$(OK)/test_install_guard: test_install_guard.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running install guard test (through the binary) ==="
	@sh test_install_guard.sh
	@echo ""
	@touch $@

$(OK)/test_release_sign: test_release_sign.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running release sign test (through the binary) ==="
	@sh test_release_sign.sh $(B)/swmtool-test
	@echo ""
	@touch $@

$(OK)/test_world_repo: test_world_repo.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running the worlds' repo test (real xbps, the agent an update) ==="
	@sh test_world_repo.sh
	@echo ""
	@touch $@

$(OK)/test_media_key: $(B)/test_media_key | $(OK)
	@echo "=== Running media-init key test (Esc reboots, Enter powers off) ==="
	@$(B)/test_media_key
	@echo ""
	@touch $@

$(OK)/test_dep_names: test_dep_names.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running the dependency file names test (BUILDDIR, -MMD) ==="
	@sh test_dep_names.sh
	@echo ""
	@touch $@

$(OK)/test_plan_gen: test_plan_gen.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running install wizard test (scripted answers, fixture disk) ==="
	@sh test_plan_gen.sh
	@echo ""
	@touch $@

$(OK)/test_release_stamp: test_release_stamp.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running release key stamp test (a key change rebuilds) ==="
	@sh test_release_stamp.sh
	@echo ""
	@touch $@

$(OK)/test_keys: $(B)/test_keys $(wildcard signify/*) | $(OK)
	@echo "=== Running keys.wrap boot-crypto tests ==="
	@$(B)/test_keys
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

# check-vfio's inner kernel named by check-vfio alone, never signed
# (decision 20); no kernel needed.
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

$(OK)/test_helper_wire: $(B)/test_helper_wire $(BUILD_TREE) ../doc/gpu.md ../installer/swmtool.c ../installer/appliance.c | swmtool-test swmtool-nokey $(OK)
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

$(OK)/test_net_uplink: $(B)/test_net_uplink | $(OK)
	@echo "=== Running net uplink tests (namespaces of its own) ==="
	@$(B)/test_net_uplink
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

$(OK)/test_f11_screen: $(B)/test_f11_screen | $(OK)
	@echo "=== Running test_f11_screen ==="
	@$(B)/test_f11_screen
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

$(OK)/test_appliance: $(B)/test_appliance ../scripts/appliance/read-boot-log.sh $(B)/mkkeys $(B)/conf_check $(B)/xbps_standin $(BUILD_TREE) | $(OK)
	@echo "=== Running the appliance lay-down test (its install half needs root) ==="
	@$(B)/test_appliance
	@echo ""
	@touch $@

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

$(OK)/test_vgfx_anv: $(B)/test_vgfx_anv | $(OK)
	@echo "=== Running test_vgfx_anv ==="
	@$(B)/test_vgfx_anv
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

$(OK)/test_mkguestrd: test_mkguestrd.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running initramfs builder tests ==="
	@sh test_mkguestrd.sh
	@echo ""
	@touch $@

$(OK)/test_mkrootfs: test_mkrootfs.sh $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Running build tool tests ==="
	@sh test_mkrootfs.sh
	@echo ""
	@touch $@

$(OK)/cover: $(BUILD_TREE) $(SRC_TREE) | $(OK)
	@echo "=== Coverage: the files held to 100% ==="
	@$(MAKE) --no-print-directory BUILDDIR=$(BUILDDIR) cover
	@echo ""
	@touch $@

$(OK)/fuzz-check: $(B)/fuzz_bus_msg $(B)/fuzz_vgpu $(B)/fuzz_vgfx \
    $(B)/fuzz_vgfx_wire $(B)/fuzz_vgfx_frame $(B)/fuzz_vkr_cs \
    $(B)/fuzz_pci $(B)/fuzz_mon_hang $(B)/fuzz_vgfx_trunk $(B)/fuzz_gfxvm_agent | $(OK)
	@echo "=== Fuzzing (fixed seed): bus, GPU, vmm-gfx, vkr, PCI, hangs ==="
	@$(MAKE) --no-print-directory BUILDDIR=$(BUILDDIR) fuzz-check
	@echo ""
	@touch $@

check: $(B)/fuzz_bus_msg $(B)/fuzz_vgpu $(B)/fuzz_vgfx $(B)/fuzz_vgfx_wire $(B)/fuzz_vgfx_frame $(B)/fuzz_vkr_cs $(B)/fuzz_pci $(B)/fuzz_mon_hang $(B)/fuzz_vgfx_trunk $(B)/fuzz_gfxvm_agent $(TESTS) $(BUS_TESTS) $(SESSION_TESTS) $(SCROTWMD_TESTS) $(ISOLATION_TESTS) $(NS_CHECK) $(VMM_TESTS) $(X86_TESTS) $(B)/mkkeys $(B)/keys_open_disk swmtool-test $(OKS)

.NOTPARALLEL: check

check-clean:
	rm -rf $(OK)

# The kernel targets' own properties (test_build.sh): a rebuild is
# byte-identical, a fragment line that does not take stops the build.  It
# runs make kernel, so it is not part of check; check-build runs it after
# the kernels are built (check-all, the nightly).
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
	@sh test_x11_integration.sh $(BUILDDIR)/bin/swm-x11/swm-x11
	@echo ""

# Wayland integration tests — headless, no GPU required.
check-wl: $(B)/wl_globals $(B)/buf_session $(B)/wl_test_client $(B)/wl_testapp $(B)/x11_test_client $(B)/ppm_region $(B)/test_session_ns $(B)/test_guru_band $(B)/wl_lock_client
	@echo "=== Running Wayland integration tests ==="
	@sh test_wl_integration.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running the guru's band (headless, two outputs) ==="
	@$(B)/test_guru_band $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region
	@echo ""
	@echo "=== Running the clipboard (headless, real clients) ==="
	@sh test_clipboard.sh $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/wl_testapp \
	    $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@echo ""
	@echo "=== Running dom0 autorun test (the musl dom0 swm-wl) ==="
	@sh test_dom0_autorun.sh
	@echo ""
	@echo "=== Running dom0 globals test (the musl dom0 swm-wl) ==="
	@sh test_dom0_globals.sh $(B)/wl_globals $(B)/buf_session
	@echo ""
	@echo "=== Running dom0 dma-buf test (a scrotwmd session, no screen VM: copy mode) ==="
	@sh test_dom0_dmabuf.sh $(BUILDDIR)/bin/swm-wl/swm-wl \
	    $(BUILDDIR)/bin/scrotwmd/scrotwmd $(B)/wl_test_client $(B)/ppm_region
	@echo ""
	@echo "=== Running dom0 lock test (the musl dom0 swm-wl) ==="
	@sh test_dom0_lock.sh $(B)/wl_testapp
	@echo ""
	@echo "=== Running dom0 noexec test (the musl dom0 swm-wl as PID 1) ==="
	@sh test_dom0_noexec.sh $(B)/test_session_ns
	@echo ""

# End-to-end tests — bus pipe only, headless, no GPU required.
check-e2e: $(E2E_TESTS)
	@echo "=== Running e2e tests ==="
	@$(B)/test_e2e
	@echo ""

# Full compositor e2e — swm-wl + scrotwmd + test client through bus,
# including rendered-pixel verification via grim (skipped if absent).
check-compositor-e2e: $(B)/wl_lock_client $(B)/wl_vkbd $(B)/wl_test_client $(B)/ppm_region $(B)/wl_testapp $(B)/ignore_term $(B)/garbage_session $(B)/linger_session $(B)/x11_test_client $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/swm-x11/swm-x11 $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@sh test_log_lines.sh $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@echo "=== Running two-monitor tests ==="
	@sh test_multihead.sh $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/wl_testapp
	@echo ""
	@echo "=== Running two-monitor launcher tests ==="
	@sh test_multihead_menu.sh $(BUILDDIR)/bin/swm-wl/swm-wl \
		$(B)/wl_test_client $(B)/ppm_region
	@echo ""
	@echo "=== Running free-window predicate tests ==="
	@sh test_win_free.sh \
		$(BUILDDIR)/bin/swm-wl/swm-wl \
		$(B)/wl_testapp \
		$(BUILDDIR)/bin/swm-x11/swm-x11 \
		$(B)/x11_test_client \
		$(B)/ppm_region
	@echo ""
	@echo "=== Running color tests (both backends) ==="
	@sh test_colors.sh \
		$(BUILDDIR)/bin/swm-wl/swm-wl \
		$(B)/wl_testapp \
		$(BUILDDIR)/bin/swm-x11/swm-x11 \
		$(B)/x11_test_client \
		$(B)/ppm_region
	@echo ""
	@echo "=== Running compositor e2e tests ==="
	@sh test_compositor_e2e.sh \
		$(BUILDDIR)/bin/swm-wl/swm-wl \
		$(BUILDDIR)/bin/scrotwmd/scrotwmd \
		$(B)/wl_test_client
	@echo ""

# X11 e2e — swm-x11 under Xvfb with real XCB clients and rendered-
# pixel verification (transient stacking parity with the wayland
# tour).  Skips cleanly if Xvfb/xdotool/import are absent.
check-x11-e2e: $(B)/x11_test_client $(B)/ppm_region $(BUILDDIR)/bin/swm-x11/swm-x11
	@echo "=== Running swm-x11 e2e tests ==="
	@sh test_x11_e2e.sh \
		$(BUILDDIR)/bin/swm-x11/swm-x11 \
		$(B)/x11_test_client \
		$(B)/ppm_region
	@echo ""
	@echo "=== Running swm-x11 two-region tests ==="
	@sh test_x11_regions.sh \
		$(BUILDDIR)/bin/swm-x11/swm-x11 \
		$(B)/x11_test_client \
		$(B)/ppm_region
	@echo ""

# Container e2e — the real deployment path: privsep launch, container
# session, real apps, rendered-pixel verification.  Needs passwordless
# sudo + a rootfs; skips cleanly otherwise.
check-container: $(B)/wl_test_client $(B)/ppm_region $(B)/wl_testapp $(B)/x11_test_client $(B)/netprobe $(B)/secprobe $(B)/test_launch_app $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@echo "=== Running container e2e tests ==="
	@sh test_container_e2e.sh \
		$(BUILDDIR)/bin/swm-wl/swm-wl \
		$(BUILDDIR)/bin/scrotwmd/scrotwmd \
		$(B)/wl_test_client
	@echo ""
	@echo "=== Running guest pointer-coordinate tests ==="
	@sh test_bus_pointer.sh \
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
# The monitor under a container that floods its standard error for 60 s
# (doc/design-gpu-blame.md): needs passwordless sudo, wtype and
# the rootfs.
check-mon-flood: $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@ROOTFS=$(ROOTFS) sh test_mon_flood.sh $(BUILDDIR)/bin/swm-wl/swm-wl \
	    $(BUILDDIR)/bin/scrotwmd/scrotwmd

# The switch suite alone: the one a stage's e2e run is, on the musl
# swm-wl and swm-vmm the appliance ships (top-level check-vm-switch
# builds them), this tree's, in its own directory in the root (the top
# Makefile's MUSL_TBD).
MUSL_ROOTDIR = $(abspath $(if $(MUSLROOT),$(MUSLROOT),$(HOME)/musl-dev))
MUSLTREE = $(MUSL_ROOTDIR)/muslbuild/tree$(abspath $(CURDIR)/..)

# fuzz_vgfx_race through the gfx VM (test_gfxvm_fuzz.sh; doc/design-gfx-
# vm.md): the top Makefile's check-gfx-fuzz, after dom0's, its
# fuzzer and dom0's vmm-gfx built in the musl root.  A test box's.
check-gfxvm-fuzz: $(B)/gfxvm_fuzz $(B)/trunk_bench
	@FAIL_ON_SKIP=1 sh test_gfxvm_fuzz.sh $(MUSL_ROOTDIR) \
	    $(MUSLTREE)/bin/vmm-gfx $(MUSLTREE)/bin/vmm-gfx/vmm-gfx
check-vm-switch: $(BUILDDIR)/bin/scrotwmd/scrotwmd $(B)/dhcp_serve \
    $(B)/dns_serve $(B)/bulk_serve $(B)/ntp_serve $(B)/vm_wire_test \
    $(B)/test_vm_switch
	@echo "=== Running VM switch port tests ==="
	@sudo -n env FAIL_ON_SKIP=1 ROOTFS=$(ROOTFS) $(B)/test_vm_switch \
	    $(MUSLTREE)/bin/swm-wl/dom0/swm-wl $(MUSLTREE)/vmm/swm-vmm

# The backup VM booted on its signed image, and the corners that can
# lose or corrupt a copy (doc/design-timemachine-place.md, "Tests"):
# KVM, mkfs.xfs and device-mapper, as root (sudo -n: the place mounted
# and put under dm-error).  The top Makefile's check-backup-vm builds the
# VMM, swm-backup and the image.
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
check-months: $(B)/test_months swmtool-test
	@echo "=== Running test_months ==="
	@unset LD_PRELOAD; sudo -n env FAIL_ON_SKIP=1 TM_DAYS=$${TM_DAYS:-92} \
	    TM_STEP_S=$${TM_STEP_S:-0} TM_SEED=$${TM_SEED:-1} $(B)/test_months \
	    $(abspath ..)

check-backup-vm: $(B)/test_backup_vm $(B)/test_place_tool $(B)/test_mon_place \
    $(NP)/base.qcow2 swmtool-test swmtool-nokey
	@echo "=== Running test_backup_vm ==="
	@unset LD_PRELOAD; sudo -n env FAIL_ON_SKIP=1 $(B)/test_backup_vm \
	    $(abspath ..)
	@echo "=== Running test_place_tool ==="
	@unset LD_PRELOAD; sudo -n env FAIL_ON_SKIP=1 $(B)/test_place_tool \
	    $(abspath ..)
	@echo "=== Running test_mon_place ==="
	@unset LD_PRELOAD; sudo -n env FAIL_ON_SKIP=1 $(B)/test_mon_place \
	    $(abspath ..)

check-vm: $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region $(B)/dhcp_serve \
    $(B)/dns_serve $(BUILDDIR)/bin/scrotwmd/scrotwmd \
    $(B)/bulk_serve $(B)/ntp_serve $(B)/vm_wire_test $(B)/test_vm_switch \
    $(B)/test_template_end $(B)/vgpu_client $(B)/vgfx_fake \
    $(B)/vm_color_client $(B)/win_copy $(B)/pci_client $(B)/panic_client \
    vmm-pcitest $(B)/trunk_echo $(B)/trunk_bench \
    $(B)/vgfx_fake_static $(B)/jail_probe
	@echo "=== Running volume tool tests ==="
	@sh test_mkvolume.sh
	@echo ""
	@echo "=== Running VM session tests ==="
	@ROOTFS=$(ROOTFS) sh test_vm_session.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running VM share tests ==="
	@ROOTFS=$(ROOTFS) sh test_vm_share.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running VM balloon tests ==="
	@ROOTFS=$(ROOTFS) sh test_vm_balloon.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running VM sandbox (browser) tests ==="
	@ROOTFS=$(ROOTFS) sh test_vm_sandbox.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running VM limits tests ==="
	@ROOTFS=$(ROOTFS) sh test_vm_limits.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running VM GPU tests ==="
	@sh test_vm_gpu.sh $(MUSLTREE)/bin/vmm-gfx/vmm-gfx
	@echo ""
	@echo "=== Running VM PCI bus tests ==="
	@sh test_vm_pci.sh $(PCITEST)/vmm/swm-vmm $(PCICENSUS)/vmm/swm-vmm
	@echo ""
	@echo "=== Running VM panic tests ==="
	@sh test_vm_panic.sh
	@echo ""
	@echo "=== Running the gfx VM's trunk tests ==="
	@sh test_vm_trunk.sh
	@echo ""
	@echo "=== Running the gfx VM's image tests ==="
	@sh test_vm_gfxvm.sh $(MUSLTREE)/bin/vmm-gfx/vmm-gfx \
	    $(BUILDDIR)/agent/scrotwmd-swap
	@echo ""
	@echo "=== Running VM switch port tests ==="
	@sudo -n env FAIL_ON_SKIP=1 ROOTFS=$(ROOTFS) $(B)/test_vm_switch \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/vmm/swm-vmm
	@echo ""
	@echo "=== Running VM browser tab tests ==="
	@ROOTFS=$(ROOTFS) sh test_vm_browser_tabs.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""
	@echo "=== Running a template's own end ==="
	@sudo -n env FAIL_ON_SKIP=1 ROOTFS=$(ROOTFS) $(B)/test_template_end \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/vmm/swm-vmm
	@echo ""

# A VM's frames as dma-bufs (doc/design-vm-frames.md), on the
# measure's test build.  The monitor gives a VM a GPU only once it has
# read the box's GPUs, which it does only as PID 1 on a kernel with
# pci-stub (lib/libsession/gpu.h, GPU_BOX_READ): from a checkout the VM
# gets -G none.  So not in check-vm, where it could only skip, and run
# here with FAIL_ON_SKIP=1: a run that cannot reach the path fails.
check-vm-dmabuf: $(B)/ppm_region
	@echo "=== Running a VM's frames as dma-bufs ==="
	@# vmm-gfx where the monitor finds it in a checkout (privsep.c,
	@# monitor_gfx_find): the musl one, when built.
	@[ ! -x $(MUSLTREE)/bin/vmm-gfx/vmm-gfx ] || install -D -m 0755 \
	    $(MUSLTREE)/bin/vmm-gfx/vmm-gfx $(BUILDDIR)/vmm-gfx/vmm-gfx
	@FAIL_ON_SKIP=1 ROOTFS=$(ROOTFS) sh test_vm_dmabuf.sh \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region
	@echo ""

# swmtool install, end to end against a loop-mounted image.  Needs root,
# the Void install tools and a reachable xbps repo; it skips cleanly when
# any is absent, so it is safe to leave in the ladder on a plain box but
# only really runs on the test box.
check-install: $(BUILDDIR)/installer/swmtool $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo "=== Running swmtool install integration test ==="
	@sh test_install.sh

# The serial console driver: a small C expect-alike that watches the
# guest serial and types a reply when a prompt appears.  Shared by the
# encrypted-boot test (LUKS passphrase at GRUB/dracut) and the swmstub
# test (username/password at the stub).  C, so the regress tree needs no
# interpreter.
$(B)/qemu_console: qemu_console.c ../lib/libsession/session_rw.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ qemu_console.c \
	    ../lib/libsession/session_rw.c

# Boots the installed image under qemu/OVMF and reads the serial console.
# Test box only (root, kvm, edk2, a repo); skips cleanly otherwise.
check-boot: $(BUILDDIR)/installer/swmtool $(BUILDDIR)/bin/scrotwmd/scrotwmd \
    $(B)/qemu_console
	@echo "=== Running swmtool install boot test (qemu/OVMF) ==="
	@sh test_boot.sh

# mkkeys lays a test ESP through the installer's provisioner (provision.c)
# and reads back what a harness needs the way the stub does: the stub
# unwraps what the installer writes, and the round trip is the test.
$(B)/mkkeys: mkkeys.c ../installer/provision.c ../installer/execute.c ../lib/libsession/session_rw.c ../lib/libsession/beneath.c ../installer/install.h ../installer/provision.h ../lib/libkeys/keys.h ../lib/libsession/session.h $(LIBKEYS) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) -D_GNU_SOURCE $(LDFLAGS) -o $@ mkkeys.c ../installer/provision.c ../installer/execute.c ../lib/libsession/session_rw.c ../lib/libsession/beneath.c $(LIBKEYS) $(COMPAT)

# The host tools the appliance proof drives (make check-appliance): the
# serial console driver, the RAM scan, the stub-way key reader, and the
# time travel suite.
appliance-tools: $(B)/qemu_console $(B)/handoff_scan $(B)/keys_open_disk \
    $(B)/ppm_region $(B)/test_travel swmtool-test

# Time travel on the installed box, through its points and a USB backup
# place (doc/design-timemachine-place.md, "Tests"): ten boots of a copy
# of the disk the install proof laid down, run by run-install-proof.sh
# (make check-appliance) as root.
$(B)/test_travel: test_travel.c netplace.c netplace.h $(RO)/e2e.o $(RO)/tally.o $(LIBCOMPAT) | $(B) $(B)/qemu_console $(B)/keys_open_disk $(B)/dhcp_serve
	$(CC) $(CFLAGS) -DREGRESS_DIR=\"$(CURDIR)\" $(LDFLAGS) -o $@ \
		test_travel.c netplace.c $(RO)/e2e.o $(RO)/tally.o $(COMPAT)

# F10's sleep and the switch's resume under QEMU (S3, then a QMP wake),
# on a disk the install proof kept.  KVM box only: /dev/kvm with nested
# KVM.  Make the disk with `make check-appliance` or
# `sh scripts/appliance/run-install-proof.sh`, with KEEP_DISK=1
# DISK=<path>, then `make check-sleep-resume IMG=<path>`.  Not in
# check-all: it needs that disk.
$(B)/test_sleep_resume: test_sleep_resume.c $(RO)/e2e.o $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_sleep_resume.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

check-sleep-resume: $(B)/qemu_console $(B)/test_sleep_resume
	@echo "=== Running sleep and resume (S3 under QEMU) ==="
	@env FAIL_ON_SKIP=1 IMG=$(IMG) $(B)/test_sleep_resume $(B)/qemu_console

# A VM session's own end at the power button, under QEMU: the decoy
# world's VM powers itself off.  The same kept disk and box as
# check-sleep-resume: `make check-power-off IMG=<path>`.  Not in
# check-all: it needs that disk.
$(B)/test_power_off: test_power_off.c $(RO)/e2e.o $(RO)/tally.o $(LIBSESSION) $(LIBCOMPAT) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_power_off.c $(RO)/e2e.o $(RO)/tally.o -L$(BUILDDIR)/lib/libsession -lsession $(COMPAT)

check-power-off: $(B)/qemu_console $(B)/test_power_off
	@echo "=== Running a VM session's power-off (under QEMU) ==="
	@env FAIL_ON_SKIP=1 IMG=$(IMG) $(B)/test_power_off $(B)/qemu_console

# A template's own end, as root on this host: one VM with no network, its
# image's mark read while it runs and after the compositor ends.  Nothing
# on the host is changed.  In check-vm too.
check-template-end: $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/test_template_end
	@echo "=== Running a template's own end ==="
	@sudo -n env FAIL_ON_SKIP=1 ROOTFS=$(ROOTFS) $(B)/test_template_end \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(BUILDDIR)/vmm/swm-vmm

# The keys tests alone, for a libkeys change: minutes, not make test's hours.
check-keys: $(B)/test_keys
	@echo "=== Running keys.wrap boot-crypto tests ==="
	@$(B)/test_keys

# The session launcher's tests alone, the dom0 fstab's, and the
# monitor's keys and share, as root.
check-session: $(B)/test_session $(B)/test_dom0_paths $(B)/test_monitor_keys $(B)/test_dmcrypt
	@echo "=== Running session unit tests as root ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_session
	@echo "=== Running dom0 path rules as root (LABEL= lines on loop devices) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_dom0_paths
	@echo "=== Running monitor_keys tests as root (the share mounted) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_monitor_keys
	@echo "=== Running dm-crypt tests as root (open's reaped) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_dmcrypt

# The installer's tests alone: the answer file, the wizard, the lay-down.
check-installer: $(B)/test_answer $(B)/test_appliance $(B)/test_appliance_release $(B)/test_provision $(B)/test_media_key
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
	@echo "=== Running media-init key test (Esc reboots, Enter powers off) ==="
	@$(B)/test_media_key

# Boots the M6 EFI stub under qemu/OVMF and drives its console.
# Needs only qemu + edk2 (no disk, no root, no kvm); skips otherwise.
check-stub: $(BUILDDIR)/swmstub/swmstub.efi $(BUILDDIR)/swmstub/swminstall.efi $(B)/qemu_console $(B)/mkkeys
	@echo "=== Running swmstub boot test (qemu/OVMF) ==="
	@sh test_stub.sh

# Boots the real M6 `host` EFISTUB kernel through the stub under qemu/OVMF.
# Skips cleanly when the host kernel is not built (check-kernel builds
# guest-std; this needs `make kernel-host`).
check-hostboot: $(BUILDDIR)/swmstub/swmstub.efi $(B)/qemu_console $(B)/mkkeys \
    $(B)/handoff_scan $(B)/ppm_region
	@echo "=== Running host EFISTUB kernel boot test (qemu/OVMF) ==="
	@sh test_host_boot.sh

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
	cd ../installer && $(MAKE) BUILDDIR=$(abspath $(BUILDDIR)) RELEASE_KEY=test KERNEL_PUB=$(TEST_KERNEL_PUB) PROG=$(abspath $(B))/swmtool-test

# swmtool built with no release key, which must lay no appliance down: its
# own name, so the test never depends on how the tree's swmtool was built.
# After swmtool-test: the two share the installer's objects.
swmtool-nokey: $(LIBKEYS) swmtool-test
	cd ../installer && $(MAKE) BUILDDIR=$(abspath $(BUILDDIR)) RELEASE_KEY= PROG=$(abspath $(B))/swmtool-nokey

check-root: $(SESSION_TESTS) $(B)/test_gfxvm_jail $(B)/jail_probe $(B)/test_e2elib $(NET_DHCP) $(B)/test_disk $(B)/test_vnet $(B)/test_resolv swmtool-test $(B)/test_session_ns $(B)/ppm_region $(B)/test_guru_band $(B)/wl_test_client $(B)/wl_lock_client
	@echo "=== Running the e2e library as root (the drop, dumpable, netns) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_e2elib
	@echo ""
	@echo "=== Running the gfx VM's book as root (its ports' send buffer) ==="
	@sudo -n $(B)/test_mon_gfxvm
	@echo ""
	@echo "=== Running the gfx VM's jail of a vmm-gfx as root (decision 26) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_gfxvm_jail $(B)/jail_probe
	@echo ""
	@echo "=== Running the net device on a real tap, which must run ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_vnet
	@echo ""
	@echo "=== Running disk selection tests as root (the kernel claim) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_disk
	@echo ""
	@echo "=== Running session unit tests as root ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_session
	@echo ""
	@echo "=== Running net tap tests as root (the live tap) ==="
	@sudo -n $(B)/test_net_tap
	@echo ""
	@echo "=== Running a home's point as root (a loop XFS with reflink) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_points_root
	@echo ""
	@echo "=== Running libtt's homes as root (a loop XFS, each session's namespace) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_libtt_root
	@echo ""
	@echo "=== Running a home's local points and a place's work, every clone (the build tree's reflink) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_mon_points
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_backup_place
	@echo ""
	@echo "=== Running net nat tests as root (the live rule) ==="
	@sudo -n $(B)/test_net_nat
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_net_uplink
	@echo ""
	@echo "=== Running net router rules as root (a client's source, rate and cap; the lease's rules) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_net_router
	@echo ""
	@echo "=== Running a switch client's resolver bind as root (the binds) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_resolv
	@echo ""
	@echo "=== Running net isolation dataplane test as root ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_net_isolation
	@echo ""
	@echo "=== Running net dhcp wire test as root (veth, scripted server) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_net_dhcp_wire $(B)
	@echo ""
	@echo "=== Running the DHCP engine told its link came up ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_dhcp_link $(B)/dhcp_serve
	@echo ""
	@echo "=== Running swm-ntp live as root (its sandbox, namespaces) ==="
	@sudo -n env FAIL_ON_SKIP=1 sh test_swm_ntp_live.sh $(B)
	@echo ""
	@echo "=== Running dmcrypt dataplane test as root (real mapping) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_dmcrypt
	@echo ""
	@echo "=== Running dom0 path rules as root (LABEL= lines on loop devices) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_dom0_paths
	@echo ""
	@echo "=== Running provision dataplane test as root (real LUKS2) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_provision
	@echo ""
	@echo "=== Running appliance lay-down test as root (swmtool install, loop) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_appliance
	@echo ""
	@echo "=== Running monitor_keys tests as root (a foreign owner) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_monitor_keys
	@echo ""
	@echo "=== Running the async channel end to end as root ==="
	@FAIL_ON_SKIP=1 sh test_async_alerts.sh $(BUILDDIR)/bin/swm-wl/swm-wl \
	    $(BUILDDIR)/bin/scrotwmd/scrotwmd
	@echo ""
	@echo "=== Running the guru's dead end as root (a test fstab) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_guru_band \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region -r
	@echo ""
	@# Last: these run the musl dom0 swm-wl (top-level check-root
	@# builds it), so one stale never keeps the suites above from running.
	@echo "=== Running the dom0 panels (the musl dom0 swm-wl, as a user) ==="
	@env FAIL_ON_SKIP=1 $(B)/test_guru_band \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region \
	    -p $(MUSLTREE)/bin/swm-wl/dom0/swm-wl
	@echo ""
	@echo "=== Running the dom0 panels as root (the musl dom0 swm-wl, its monitor) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(B)/test_guru_band \
	    $(BUILDDIR)/bin/swm-wl/swm-wl $(B)/ppm_region \
	    -P $(MUSLTREE)/bin/swm-wl/dom0/swm-wl
	@echo ""
	@echo "=== Running dom0 noexec as root (a container on a noexec disk) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(if $(MUSLROOT),MUSLROOT=$(MUSLROOT)) \
	    sh test_dom0_noexec.sh $(B)/test_session_ns
	@echo ""
	@echo "=== Running the dom0 as PID 1, headless (it runs no program) ==="
	@sudo -n env FAIL_ON_SKIP=1 $(if $(MUSLROOT),MUSLROOT=$(MUSLROOT)) \
	    sh test_dom0_pid1.sh
	@echo ""

SEAT_CHECK = $(B)/test_seat $(B)/test_seat_live

# Seat integration: the monitor serving a real libseat client.
# Needs root (the monitor is root) and stops the system seat manager
# for the duration, so it is not part of plain check.
check-seat: $(SEAT_CHECK) $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo "=== Running seat tests (requires sudo) ==="
	@sh test_seat_monitor.sh $(BUILDDIR)/bin/swm-wl/swm-wl
	@echo ""

# A root in the store carries its .old_root: the launcher makes none.
check-ns: $(NS_TESTS)
	@echo "=== Running namespace security tests (requires sudo) ==="
	@if [ -d "$(ROOTFS)/bin" ]; then \
		sudo -n mkdir -p -m 0755 "$(ROOTFS)/.old_root"; \
		sudo -n cp -f $(B)/ns_verifier "$(ROOTFS)/bin/ns_verifier"; \
	fi
	@sudo $(B)/test_ns_security $(ROOTFS)
	@echo ""
	@echo "=== Running the gpu container's render node group (requires sudo) ==="
	@sh test_gpu_group.sh $(B)/test_launch_app $(ROOTFS)
	@echo ""

clean:
	rm -f $(TESTS) $(BUS_TESTS) $(SESSION_TESTS) $(SCROTWMD_TESTS) $(ISOLATION_TESTS) \
		$(E2E_TESTS) $(NS_TESTS) $(VMM_TESTS) $(B)/test_vmm_halt $(B)/test_vmm_load $(B)/vm_wire_test $(B)/test_signify \
		$(B)/wl_test_client $(B)/wl_testapp $(B)/x11_test_client $(B)/netprobe $(B)/*.tmp \
		$(B)/secprobe $(B)/ignore_term $(B)/garbage_session $(B)/linger_session \
		$(B)/ppm_region $(B)/dmcrypt_luks_probe $(B)/keys_data_key_file \
		$(B)/keys_open_disk $(B)/handoff_scan $(B)/test_vm_switch \
		$(B)/xdg-shell-protocol.h $(B)/xdg-shell-protocol.c \
		$(B)/wlr-layer-shell-unstable-v1-client.h $(B)/wlr-layer-shell-unstable-v1-protocol.c \
		$(B)/xdg-activation-v1-client.h $(B)/xdg-activation-v1-protocol.c \
		$(B)/xdg-decoration-unstable-v1-client.h $(B)/xdg-decoration-unstable-v1-protocol.c
	rm -rf $(COVER) $(B)/fuzz_check

.PHONY: netplace-vm check-months check-gfxvm-fuzz check-mon-flood check-tsan vmm-brk vmm-pcitest ada-probes measure-volume measure-files nested-handoff check-build check-clean suite-trees appliance-tools check-keys check-session check-installer swmtool-test swmtool-nokey check-seat check-root check-musl-vmm all check check-x11 check-wl check-e2e check-compositor-e2e check-x11-e2e check-container check-ns check-vm check-backup-vm check-vm-dmabuf check-vm-switch check-sleep-resume check-power-off check-template-end check-stub check-hostboot kvm-tests fuzz fuzz-check cover bench-vnet bench-trunk clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
