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

# scrotwmd — headless wlroots compositor (session daemon)

include ../../mk/cc.mk
CFLAGS += $(TREE_CFLAGS)
CFLAGS += -D_GNU_SOURCE -DWLR_USE_UNSTABLE
CFLAGS += -I$(B)
# pkg-config asked once, not at each expansion of CFLAGS and LDLIBS: an
# object's command is expanded at every make (if_changed, mk/cc.mk).
WLR_PKGS = wlroots-0.20 xkbcommon wayland-server libdrm pixman-1 egl
WLR_CFLAGS := $(shell pkg-config --cflags $(WLR_PKGS))
WLR_LIBS := $(shell pkg-config --libs $(WLR_PKGS))
CFLAGS += $(WLR_CFLAGS)

B = $(BUILDDIR)/bin/scrotwmd
LDFLAGS += -L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
LDLIBS += -lbus -lcompat
LDLIBS += $(WLR_LIBS)

SCANNER = wayland-scanner

# wlroots' wlr_layer_shell_v1.h includes this generated header.
PROTO_HDR = $(B)/wlr-layer-shell-unstable-v1-protocol.h

PROG = $(B)/scrotwmd

# A test build whose reads take the GL sync object even where EGL makes
# native fences (main.c SWD_COPY_GL_SYNC), for test_e2e's GL sync leg
# on a GPU that has them.  Never shipped.
GLSYNC = $(B)/scrotwmd-glsync
GLSYNC_OBJS = $(B)/main-glsync.o $(filter-out $(B)/main.o,$(OBJS))

# A test build that reads no frame (main.c SWD_COPY_NO_READ), for the
# rendering-only runs of the browser measure.  Never shipped.
NOREAD = $(B)/scrotwmd-noread
NOREAD_OBJS = $(B)/main-noread.o $(filter-out $(B)/main.o,$(OBJS))

# A test build whose xwayland-satellite is a stand-in in regress
# (xsat_double.sh), for test_compositor_e2e's 9x.  Never shipped.
XSAT = $(B)/scrotwmd-xsat
XSAT_OBJS = $(B)/main-xsat.o $(filter-out $(B)/main.o,$(OBJS))

# The screen: scrotwmd's screen role, a link of
# its own with no input code, the scene executor on GLES2.
SCREEN = $(B)/swm-screen
SCREEN_OBJS = $(B)/screen.o $(B)/screen_draw.o $(B)/bufs.o

all: $(PROG) $(GLSYNC) $(NOREAD) $(XSAT) $(SCREEN)

cmd_ld = $(CC) $(LDFLAGS) -o $@ $(filter %.o,$^) $(LDLIBS)

$(SCREEN): LDLIBS = -lbus -lcompat $$(pkg-config --libs \
	wlroots-0.20 wayland-server egl gbm libdrm pixman-1)
$(SCREEN): $(SCREEN_OBJS) $(BUILDDIR)/lib/libbus/libbus.a \
    $(BUILDDIR)/lib/libcompat/libcompat.a FORCE | $(B)
	$(call if_changed,ld)

$(B)/screen.o: private CFLAGS += $$(pkg-config --cflags gbm)

-include $(SCREEN_OBJS:.o=.d)

$(PROTO_HDR): ../swm-wl/wlr-layer-shell-unstable-v1.xml | $(B)
	$(SCANNER) server-header $< $@.tmp && mv $@.tmp $@

# The init role (guest.c) and the guest's own parsers, compiled from
# where their host tests find them: the command line and the boot
# count the guest reads, the modules list, os-release, and the fold
# of a session's name into its uid.
GUEST_SRCS = ../../kernel/fb_cmdline.c ../../kernel/count.c \
	../../kernel/resolv.c \
	../../kernel/modules.c ../../kernel/osrelease.c \
	../../lib/libsession/session_uid.c \
	../../lib/libsession/session_rw.c \
	../../lib/libsession/session_caps.c \
	../../lib/libsession/seccomp.c \
	../../lib/libsession/seccomp_app.c \
	../../lib/libsession/dbus.c \
	../../lib/libsession/net_tap.c \
	../../lib/libsession/net_agent.c \
	../../lib/libsession/gfxvm_agent.c \
	../../lib/libsession/gfxvm_jail.c \
	../../lib/libsession/net_rec.c \
	../../lib/libsession/sysfs.c \
	../../lib/libsession/beneath.c \
	../../lib/libsession/net_dhcp.c \
	../../lib/libsession/net_dns.c \
	../../lib/libsession/net_ntp.c \
	../../lib/libsession/net_nat.c \
	../../lib/libsession/net_nl.c \
	../../lib/libsession/net_wifi.c \
	../../lib/libsession/qz.c \
	../../lib/libsession/stop_order.c
# swm-wl's own: the seat's clipboard (wl_clip.h), the log sink (wl_log.h),
# the stop's close (wl_close.h), an open menu and the pointer (wl_menu.h).
CLIP_SRCS = ../swm-wl/wl_clip.c ../swm-wl/wl_log.c ../swm-wl/wl_close.c \
	../swm-wl/wl_menu.c
OBJS = $(B)/main.o $(B)/bufs.o $(B)/frame_copy.o $(B)/frame_give.o \
	$(B)/chromium_flags.o $(B)/spawn_cmd.o \
	$(B)/guest.o \
	$(B)/guest_frame.o \
	$(B)/guest_gpu.o \
	$(B)/guest_kms.o $(B)/guest_mesa.o $(B)/guest_nv.o $(B)/guest_wifi.o \
	$(B)/guest_qz.o \
	$(addprefix $(B)/, $(notdir $(GUEST_SRCS:.c=.o))) \
	$(addprefix $(B)/, $(notdir $(CLIP_SRCS:.c=.o)))

$(PROG) $(GLSYNC) $(NOREAD) $(XSAT): $(BUILDDIR)/lib/libbus/libbus.a \
    $(BUILDDIR)/lib/libcompat/libcompat.a FORCE | $(B)
	$(call if_changed,ld)
$(PROG): $(OBJS)
$(GLSYNC): $(GLSYNC_OBJS)
$(NOREAD): $(NOREAD_OBJS)
$(XSAT): $(XSAT_OBJS)

$(B)/main.o: $(PROTO_HDR)

$(B)/main-glsync.o: CFLAGS += -DSWD_COPY_GL_SYNC
$(B)/main-noread.o: CFLAGS += -DSWD_COPY_NO_READ
$(B)/main-xsat.o: CFLAGS += \
	-DXWL_SATELLITE='"$(abspath ../../regress/xsat_double.sh)"'
$(B)/main-glsync.o $(B)/main-noread.o $(B)/main-xsat.o: main.c $(PROTO_HDR) \
    FORCE | $(B)
	$(call if_changed,cc)

cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/%.o: %.c FORCE | $(B)
	$(call if_changed,cc)

$(B)/%.o: ../../kernel/%.c FORCE | $(B)
	$(call if_changed,cc)

$(B)/%.o: ../swm-wl/%.c FORCE | $(B)
	$(call if_changed,cc)

$(B)/%.o: ../../lib/libsession/%.c FORCE | $(B)
	$(call if_changed,cc)

-include $(OBJS:.o=.d) $(B)/main-glsync.d $(B)/main-noread.d \
	$(B)/main-xsat.d

$(B):
	mkdir -p $@

# --- the guest agent: the same sources, linked static -----------------------
#
# Built in the musl root (the top Makefile's agent), against the dom0
# prefix mk/agent.mk builds: the same wlroots, the same Mesa, the same
# pins as the dom0's swm-wl (bin/swm-wl/upstream).  The prefix's
# pkgconfig alone, then the root's for expat and libffi.  The prefix is
# DOM0's, the root's, every tree's (the top Makefile passes DOM0).  Its
# stamp, written last by each build of it, is a prerequisite of each
# object and link, so a prefix built or installed again compiles and
# links the agent again: not the times of its headers and archives,
# which meson's install keeps from the build, older than an agent made
# before the install.  The link takes the dom0's rules
# (bin/swm-wl/Makefile): C++ for Intel's compiler, the thread stack
# Mesa's threads need, -static-pie, and a link that warns fails.  It
# keeps its symbols in build/agent/scrotwmd.full, which the top Makefile
# splits into the stripped agent and its .debug, and its link map beside
# it, .map: the archive members it took, Mesa's among them.

DOM0 ?= $(BUILDDIR)/dom0
AGENT_PREFIX = $(DOM0)/prefix
PREFIX_DONE = $(DOM0)/.prefix-done
A = $(BUILDDIR)/agent

# The net VM's DHCP engine and PID 1's side of it: built in (net_dhcp.h).
$(B)/net_dhcp.o $(A)/obj/net_dhcp.o: CFLAGS += -DSWM_NETVM_DHCP
HOST_PC_PATH = $(shell pkg-config --variable=pc_path pkg-config 2>/dev/null)
AGENT_PKG = PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR=$(AGENT_PREFIX)/lib/pkgconfig:$(AGENT_PREFIX)/share/pkgconfig:$(HOST_PC_PATH) pkg-config
AGENT_LIBS = wlroots-0.20 xkbcommon wayland-server libdrm egl
AGENT_CFLAGS = $(filter-out -I$(B) $(shell pkg-config --cflags $(AGENT_LIBS) 2>/dev/null),$(CFLAGS)) \
	-I$(A)/obj $(shell $(AGENT_PKG) --static --cflags $(AGENT_LIBS))
# Mesa's threads take the default stack, musl's small one unless the
# binary names its own (bin/swm-wl/Makefile, DOM0_THREAD_STACK).
AGENT_THREAD_STACK = 2097152
# The guest's 3D paths (doc/design-vm-guest-gpu.md): zink, taken by name,
# as no reference from outside zink pulls it into a link (mesa.patch's
# swm_zink), and the Venus driver, which guest_vk.c calls, as a part
# (mk/part.mk): its archive whole in one object, global only its vk_icd*
# entry points, as vmm-gfx links anv.  Linked as an archive, it lost
# every function its entry point tables alone name, by weak reference:
# its vkCreateDevice was NULL.  No other binary links either.
AGENT_LDLIBS = -lbus -lcompat -Wl,--require-defined=swm_zink \
	$(shell $(AGENT_PKG) --static --libs $(AGENT_LIBS)) \
	-lstdc++ -lm -Wl,-z,stack-size=$(AGENT_THREAD_STACK)
VENUS = $(A)/venus.o
# The Vulkan headers of the Mesa the Venus driver is built from, for
# guest_vk.c: Mesa installs none (as bin/vmm-gfx/Makefile's MESA_INC).
MESA_VER := $(shell awk '$$1 == "mesa" { print $$2 }' ../swm-wl/upstream)
MESA_INC = $(DOM0)/src/mesa-$(MESA_VER)/include
AGENT_OBJS = $(A)/obj/main.o $(A)/obj/bufs.o $(A)/obj/frame_copy.o \
	$(A)/obj/frame_give.o $(A)/obj/chromium_flags.o $(A)/obj/spawn_cmd.o \
	$(A)/obj/guest.o \
	$(A)/obj/guest_frame.o \
	$(A)/obj/guest_gpu.o $(A)/obj/guest_kms.o $(A)/obj/guest_mesa.o \
	$(A)/obj/guest_nv.o $(A)/obj/guest_wifi.o $(A)/obj/guest_qz.o \
	$(A)/obj/guest_vk.o \
	$(addprefix $(A)/obj/, $(notdir $(GUEST_SRCS:.c=.o))) \
	$(addprefix $(A)/obj/, $(notdir $(CLIP_SRCS:.c=.o)))
AGENT_PROTO_HDR = $(A)/obj/wlr-layer-shell-unstable-v1-protocol.h
AGENT_SCANNER = $(AGENT_PREFIX)/bin/wayland-scanner

static: $(A)/scrotwmd.full $(A)/test_vdrm $(A)/test_egl_name \
    $(A)/swm-screen.full

# swm-screen, static: the agent's Mesa and wlroots, linked again with
# the screen's objects alone.  Its symbols prove the role: Mesa's iris
# in it, swm_iris_read_async defined (scrotwmd's own check refuses it
# there); no Wayland socket, no libinput, no xkbcommon state, no seat,
# no decoder of KEY, POINTER or SURFACE_CONFIGURE; nothing it could
# load.
SCREEN_AGENT_OBJS = $(A)/obj/screen.o $(A)/obj/screen_draw.o $(A)/obj/bufs.o
$(A)/swm-screen.full: cmd_ld = $(CC) -static-pie \
	-L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libcompat \
	-Wl,--gc-sections -o $@ $(SCREEN_AGENT_OBJS) -lbus -lcompat \
	$(shell $(AGENT_PKG) --static --libs wlroots-0.20 egl gbm libdrm) \
	-lstdc++ -lm -Wl,-z,stack-size=$(AGENT_THREAD_STACK) \
	2> $@.link || { cat $@.link >&2; exit 1; }; \
	! grep -qi warning $@.link || { cat $@.link >&2; rm -f $@; \
	echo "swm-screen: the static link warns" >&2; exit 1; }; \
	nm $@ | grep -qE ' [Tt] iris_screen_create$$' || { rm -f $@; \
	echo "swm-screen has not Mesa's iris built in" >&2; exit 1; }; \
	nm $@ | grep -qE ' [RrDd] swm_iris_read_async$$' || { rm -f $@; \
	echo "swm-screen does not define swm_iris_read_async" >&2; \
	exit 1; }; \
	! nm $@ | grep -qE ' [TtWw] (wl_display_add_socket[a-z_]*|libinput_[a-z_]+|xkb_state_[a-z_]+|wlr_seat_[a-z_]+|bus_handle_(key|pointer|configure))$$' || \
	{ rm -f $@; echo "swm-screen has a socket or input code" >&2; \
	exit 1; }; \
	! nm $@ | grep -qE ' [TtWw] _*dlopen$$' && \
	! strings -a $@ | grep -qE '_gbm\.so|_dri\.so|libgallium[^ ]*\.so' || \
	{ rm -f $@; echo "swm-screen can load a library" >&2; exit 1; }
$(A)/swm-screen.full: $(SCREEN_AGENT_OBJS) $(PREFIX_DONE) \
    $(BUILDDIR)/lib/libbus/libbus.a $(BUILDDIR)/lib/libcompat/libcompat.a \
    FORCE
	$(call if_changed,ld)

# test_vdrm (regress/), static beside the agent and linked with the same
# Mesa archive, libvdrm's: given no device file, no device and no vtest
# socket (top Makefile's check-build, test_build.sh).
cmd_cc_agent = $(CC) $(AGENT_CFLAGS) -MMD -MP -c -o $@ $<
$(A)/obj/test_vdrm.o: ../../regress/test_vdrm.c FORCE | $(A)/obj
	$(call if_changed,cc_agent)

$(A)/test_vdrm: cmd_ld = $(CC) -static-pie -Wl,--gc-sections -o $@ \
	$(A)/obj/test_vdrm.o \
	-L$(AGENT_PREFIX)/lib -lgallium-$(MESA_VER) -ldrm -lm -lpthread
$(A)/test_vdrm: $(A)/obj/test_vdrm.o $(PREFIX_DONE) FORCE
	$(call if_changed,ld)

# test_egl_name (regress/), static beside the agent and linked with
# swm-screen's EGL, its ioctl wrapped to count the driver's: EGL's driver
# name asked makes no screen (mesa.patch; test_build.sh runs it).
$(A)/obj/test_egl_name.o: ../../regress/test_egl_name.c FORCE | $(A)/obj
	$(call if_changed,cc_agent)

$(A)/test_egl_name: cmd_ld = $(CC) -static-pie -Wl,--gc-sections \
	-Wl,--wrap=ioctl -o $@ $(A)/obj/test_egl_name.o \
	$(shell $(AGENT_PKG) --static --libs egl gbm libdrm) \
	-lstdc++ -lm -Wl,-z,stack-size=$(AGENT_THREAD_STACK)
$(A)/test_egl_name: $(A)/obj/test_egl_name.o $(PREFIX_DONE) FORCE
	$(call if_changed,ld)

$(A)/scrotwmd.full: cmd_ld = $(CC) -static-pie \
	-L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libcompat \
	-Wl,--gc-sections -Wl,-Map=$@.map -o $@ $(AGENT_OBJS) $(VENUS) \
	$(AGENT_LDLIBS) 2> $@.link || { cat $@.link >&2; exit 1; }; \
	! grep -qi warning $@.link || { cat $@.link >&2; rm -f $@; \
	echo "scrotwmd: the static link warns" >&2; exit 1; }
$(A)/scrotwmd.full: $(AGENT_OBJS) $(VENUS) $(PREFIX_DONE) \
    $(BUILDDIR)/lib/libbus/libbus.a $(BUILDDIR)/lib/libcompat/libcompat.a \
    FORCE
	$(call if_changed,ld)

# The hostile agent of test_vm_gfxvm.sh's leg 9 (doc/design-gfx-vm.md, PR
# 3c-2): the same objects, gfxvm_agent.c built again with GFXVM_SWAP, so
# a later slot names slot 1's G as its own.  A test's alone: the image
# never takes it (the top Makefile's AGENT_CHECKS refuses its name in
# the shipped agent), and only check-vm's leg appends it.
SWAP_OBJS = $(filter-out $(A)/obj/gfxvm_agent.o,$(AGENT_OBJS)) \
	$(A)/obj/gfxvm_agent_swap.o
static-swap: $(A)/scrotwmd-swap.full

$(A)/obj/gfxvm_agent_swap.o: AGENT_CFLAGS += -DGFXVM_SWAP
$(A)/obj/gfxvm_agent_swap.o: ../../lib/libsession/gfxvm_agent.c \
    $(PREFIX_DONE) FORCE | $(A)/obj
	$(call if_changed,cc_agent)

$(A)/scrotwmd-swap.full: cmd_ld = $(CC) -static-pie \
	-L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libcompat \
	-Wl,--gc-sections -o $@ $(SWAP_OBJS) $(VENUS) $(AGENT_LDLIBS) \
	2> $@.link || { cat $@.link >&2; exit 1; }; \
	! grep -qi warning $@.link || { cat $@.link >&2; rm -f $@; \
	echo "scrotwmd (swap): the static link warns" >&2; exit 1; }
$(A)/scrotwmd-swap.full: $(SWAP_OBJS) $(VENUS) $(PREFIX_DONE) \
    $(BUILDDIR)/lib/libbus/libbus.a $(BUILDDIR)/lib/libcompat/libcompat.a \
    FORCE
	$(call if_changed,ld)

include ../../mk/part.mk

$(VENUS): $(AGENT_PREFIX)/lib/libvulkan_virtio.a $(PREFIX_DONE) \
    ../../mk/part.mk | $(A)/obj
	$(PART)

$(AGENT_OBJS) $(SCREEN_AGENT_OBJS) $(A)/obj/test_vdrm.o: $(PREFIX_DONE)

$(AGENT_PROTO_HDR): ../swm-wl/wlr-layer-shell-unstable-v1.xml | $(A)/obj
	$(AGENT_SCANNER) server-header $< $@.tmp && mv $@.tmp $@

$(A)/obj/%.o: %.c $(AGENT_PROTO_HDR) FORCE | $(A)/obj
	$(call if_changed,cc_agent)

$(A)/obj/guest_vk.o: AGENT_CFLAGS += -I$(MESA_INC)

$(A)/obj/%.o: ../swm-wl/%.c FORCE | $(A)/obj
	$(call if_changed,cc_agent)

$(A)/obj/%.o: ../../kernel/%.c FORCE | $(A)/obj
	$(call if_changed,cc_agent)

$(A)/obj/%.o: ../../lib/libsession/%.c FORCE | $(A)/obj
	$(call if_changed,cc_agent)

-include $(AGENT_OBJS:.o=.d) $(SCREEN_AGENT_OBJS:.o=.d) $(A)/obj/test_vdrm.d \
	$(A)/obj/gfxvm_agent_swap.d

$(A)/obj:
	mkdir -p $@

# The agent's own objects and binaries go; the dom0 prefix it links,
# in the musl root, is mk/agent.mk's, rebuilt only when a pin changes,
# and stays.
clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(PROTO_HDR) $(PROTO_HDR).tmp $(PROG)
	rm -f $(SCREEN) $(SCREEN_OBJS) $(SCREEN_OBJS:.o=.d)
	rm -f $(GLSYNC) $(NOREAD) $(XSAT) $(B)/main-glsync.o \
	    $(B)/main-noread.o $(B)/main-xsat.o $(B)/main-glsync.d \
	    $(B)/main-noread.d $(B)/main-xsat.d
	rm -f $(B)/*.o.cmd $(PROG).cmd $(GLSYNC).cmd $(NOREAD).cmd $(XSAT).cmd \
	    $(SCREEN).cmd $(A)/scrotwmd.full.cmd $(A)/scrotwmd-swap.full.cmd \
	    $(A)/swm-screen.full.cmd $(A)/test_vdrm.cmd
	rm -rf $(A)/obj $(A)/scrotwmd $(A)/scrotwmd.full $(A)/scrotwmd.debug \
	    $(A)/scrotwmd.full.map $(A)/test_vdrm $(VENUS) \
	    $(A)/scrotwmd-swap.full $(A)/scrotwmd-swap.full.link \
	    $(A)/swm-screen.full $(A)/swm-screen.full.link

.PHONY: all clean static static-swap

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
