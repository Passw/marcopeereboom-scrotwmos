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

# swm-wl -- the Wayland compositor: the tree's, dynamic, and the dom0's,
# static (static, below).

include ../../mk/cc.mk
SCANNER	= wayland-scanner
# The build's version and the commit's date, from the VERSION_FILE the
# top make gives (mk/version.mk): VERSION on a release, else
# VERSION+g<commit>.
ifneq ($(MAKECMDGOALS),clean)
ifeq ($(VERSION_FILE),)
$(error no VERSION_FILE: make swm-wl from the tree's top)
endif
BUILDVERSION :=	$(word 1,$(file <$(VERSION_FILE)))
BUILDDATE :=	$(word 2,$(file <$(VERSION_FILE)))
ifeq ("$(BUILDDATE)", "")
$(error no version in $(VERSION_FILE): make swm-wl from the tree's top)
endif
endif
# The release, as F9 says it: release/VERSION, the one place it is set.
SWM_VERSION :=	$(shell cat ../../release/VERSION)
# pkg-config asked once, when first used (once, mk/cc.mk).
PC_CFLAGS =	$(call once,PC_CFLAGS,pkg-config --cflags wlroots-0.20 xkbcommon wayland-server freetype2 fontconfig gbm libdrm libinput)
PC_LIBS =	$(call once,PC_LIBS,pkg-config --libs wlroots-0.20 xkbcommon wayland-server pixman-1 freetype2 fontconfig gbm libdrm libinput)
CFLAGS	+= $(TREE_CFLAGS) -D_GNU_SOURCE -DWLR_USE_UNSTABLE $(PC_CFLAGS)
# The host's root as a container's (--rootfsislash-is-ok-with-me): this
# build's, a dev and test one; the dom0's (DOM0_CFLAGS) has no such flag.
CFLAGS +=	-DSWM_HOST_ROOTFS
# The version and the build where they are said, main.c (F9, the log) and
# wl_panel.c (the build's date), on those objects alone: a new commit
# compiles them and nothing else (value_file, mk/cc.mk).
VERSION_FLAGS =	-DSWM_VERSION=\"$(SWM_VERSION)\" -DSWM_BUILDSTR=\"$(BUILDVERSION)\"
DATE_FLAGS =	-DSWM_BUILDDATE=\"$(BUILDDATE)\"

CFLAGS +=	-I$(B)

PROG =		swm-wl
SRCS =		main.c stubs.c guru_set.c wl_answer.c \
		wl_bar.c wl_clip.c wl_close.c wl_ctl.c wl_cursor.c \
		wl_dmabuf.c wl_guru.c wl_fbuf.c \
		wl_f1.c wl_f2.c wl_f3.c wl_f4.c wl_f5.c wl_f6.c \
		wl_devvm.c wl_f7.c wl_f8.c wl_f9.c wl_f10.c wl_f11.c wl_f12.c \
		wl_fchan.c wl_fscreen.c \
		wl_import.c wl_layer.c wl_scene.c wl_screen.c \
		wl_log.c wl_lock.c wl_menu.c wl_open.c wl_out.c wl_panel.c \
		wl_relay.c \
		wl_session.c wl_xwayland.c
# The tree's archives, which the dom0's links too.
DPADD =		$(BUILDDIR)/lib/libswm/libswm.a $(BUILDDIR)/lib/libbus/libbus.a \
		$(BUILDDIR)/lib/libsession/libmonitor.a \
		$(BUILDDIR)/lib/libtt/libtt.a \
		$(BUILDDIR)/lib/libsession/libsession.a \
		$(BUILDDIR)/lib/libkeys/libkeys.a \
		$(BUILDDIR)/lib/libcompat/libcompat.a
LDFLAGS	=	-Wl,--gc-sections -Wl,-z,now
LDADD =		$(DPADD) $(PC_LIBS) -lxcb -lm

PROTO_HDR =	$(B)/wlr-layer-shell-unstable-v1-protocol.h \
		$(B)/wlr-output-power-management-unstable-v1-protocol.h
CLEANFILES =	$(PROTO_HDR) $(B)/*.tmp
CLEANDIRS =	$(D)
include ../../mk/bsd.prog.mk

$(B)/wlr-layer-shell-unstable-v1-protocol.h: wlr-layer-shell-unstable-v1.xml | $(B)
	$(SCANNER) server-header $< $@.tmp && mv $@.tmp $@

$(B)/wlr-output-power-management-unstable-v1-protocol.h: \
    wlr-output-power-management-unstable-v1.xml | $(B)
	$(SCANNER) server-header $< $@.tmp && mv $@.tmp $@

$(OBJS): $(PROTO_HDR)
$(B)/main.o: CFLAGS += $(VERSION_FLAGS)
$(B)/wl_panel.o: CFLAGS += $(DATE_FLAGS)
$(B)/main.o: $(call value_file,$(B)/.version,VERSION_FLAGS)
$(B)/wl_panel.o: $(call value_file,$(B)/.date,DATE_FLAGS)

# A test build's swm-wl (regress/test_ctl.sh), never installed: a
# program's keyboard is a device's (main.c, SWM_TEST_KEYS), so a test
# types what a real keyboard does.  main.c alone is built again; the
# rest are the swm-wl's objects.  Its name is swm-wl, in a directory of
# its own: its log lines say "swm-wl:", as the tests read them.
TK =		$(B)/testkeys
TESTKEYS_OBJS =	$(B)/main-testkeys.o $(filter-out $(B)/main.o,$(OBJS))
testkeys: $(TK)/swm-wl
$(B)/main-testkeys.o: CFLAGS += $(VERSION_FLAGS) -DSWM_TEST_KEYS \
    -DSWM_TEST_BUILD
$(B)/main-testkeys.o: main.c $(PROTO_HDR) $(MKDEPS) \
    $(call value_file,$(B)/.version,VERSION_FLAGS) | $(B)
	$(cmd_cc)
cmd_ld_testkeys = $(CC) $(LDFLAGS) -o $@ $(TESTKEYS_OBJS) $(LDADD)
$(TK):
	mkdir -p $@
$(TK)/swm-wl: $(TESTKEYS_OBJS) $(DPADD) $(MKDEPS) | $(TK)
	$(cmd_ld_testkeys)
CLEANFILES +=	$(B)/main-testkeys.o $(B)/main-testkeys.d
CLEANDIRS +=	$(TK)
.PHONY: testkeys

# --- the dom0 compositor: static, minimal wlroots --------------------------
# mk/agent.mk FLAVOR=dom0 builds the static stack (drm+libinput backends,
# libseat client-only, no vulkan/xwayland) into DOM0_PREFIX, and wlroots
# again with no renderer and no allocator named into DOM0_WLR: pixman,
# dumb buffers and shared memory alone, no EGL, GBM or GLES2, so no Mesa.
# pkg-config reads DOM0_WLR first: this target links swm-wl against that
# wlroots and the stack's other archives, with the XWayland stub
# (wl_xwayland_stub.c) and no fontconfig/xcb -- the dom0 has no gbm probe (it
# refuses linux-dmabuf), wl_bar.c is freetype-only, and main.c/wl.h are
# X11-free.  Fully static: libudev is libudev-zero (static, daemonless, built
# into the prefix by mk/agent.mk), so libinput/wlroots link libudev.a and the
# -static-pie link below leaves NO interpreter and NO DT_NEEDED -- one
# binary, the initramfs-as-OS TCB -- and is loaded at a random address.
# The prefix is DOM0's, the root's, every tree's (the top Makefile
# passes DOM0).  Its stamp, written last by each build of it, is a
# prerequisite of each object and of the link: not the times of the
# prefix's headers and archives, which meson's install keeps from the
# build, older than a swm-wl made before the install.
DOM0 ?=		$(BUILDDIR)/dom0
DOM0_PREFIX =	$(DOM0)/prefix
DOM0_WLR =	$(DOM0)/wlr-pixman/prefix
PREFIX_DONE =	$(DOM0)/.prefix-done
D =		$(BUILDDIR)/bin/swm-wl/dom0
DOM0_PKG =	$(call dom0_pkg,$(DOM0))
DOM0_LIBS =	wlroots-0.20 xkbcommon wayland-server pixman-1 freetype2 libdrm libinput
DOM0_PC_CFLAGS =	$(call once,DOM0_PC_CFLAGS,$(DOM0_PKG) --cflags $(DOM0_LIBS))
DOM0_PC_LIBS =	$(call once,DOM0_PC_LIBS,$(DOM0_PKG) --static --libs $(DOM0_LIBS))
DOM0_CFLAGS =	$(TREE_LEVEL) $(TREE_CFLAGS) -D_GNU_SOURCE -DWLR_USE_UNSTABLE \
		-DSWM_DOM0 \
		-I$(B) \
		$(DOM0_PC_CFLAGS)
# A TEST release's swm-wl (the top Makefile's TEST dom0): its crash key,
# main.c's.
TEST_CRASH ?=	0
# The tree's sources, with the XWayland stub for XWayland.
DOM0_SRCS =	$(filter-out wl_xwayland.c,$(SRCS)) wl_xwayland_stub.c
DOM0_OBJS =	$(addprefix $(D)/, $(DOM0_SRCS:.c=.o))
# wlroots' private requires come in link order; none is Mesa's.
DOM0_LDLIBS =	$(DPADD) $(DOM0_PC_LIBS) -lm

static: $(D)/swm-wl

$(D):
	mkdir -p $@

# Reuse the dynamic build's generated protocol headers (-I$(B)).
$(DOM0_OBJS): $(PROTO_HDR) $(PREFIX_DONE)
# The version and the build, as above.
$(D)/main.o: DOM0_CFLAGS += $(VERSION_FLAGS) \
    $(if $(filter 1,$(TEST_CRASH)),-DSWM_TEST_CRASH -DSWM_TEST_BUILD)
$(D)/wl_panel.o: DOM0_CFLAGS += $(DATE_FLAGS)
$(D)/main.o: $(call value_file,$(D)/.version,VERSION_FLAGS) \
    $(call value_file,$(D)/.test-crash,TEST_CRASH)
$(D)/wl_panel.o: $(call value_file,$(D)/.date,DATE_FLAGS)

cmd_cc_dom0 = $(CC) $(DOM0_CFLAGS) -MMD -MP -c -o $@ $<
$(D)/%.o: %.c $(MKDEPS) | $(D)
	$(cmd_cc_dom0)

-include $(wildcard $(D)/*.d)

# Relinked when the prefix is built again (a new pin), not only ours.
$(D)/swm-wl: $(DOM0_OBJS) $(DPADD) $(PREFIX_DONE) $(MKDEPS) | $(D)
	$(cmd_ld_dom0)
cmd_ld_dom0 = $(CC) $(LDFLAGS) -static-pie -o $@ $(DOM0_OBJS) $(DOM0_LDLIBS) \
	$(ld_quiet)

.PHONY: static
